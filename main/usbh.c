#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "usb/usb_host.h"

#include "usbh.h"

// Network tasks stay on core 0 (the ESP-IDF default); everything USB runs here.
#define USB_CORE            1
#define HOST_TASK_PRIO      6
#define CLIENT_TASK_PRIO    5

// The ESP32-S3 controller has this many host channels, and the stack holds one
// for every open endpoint (hcd_pipe_alloc in espressif/usb), control endpoints
// included, for as long as the endpoint is open. The hub's own two are not
// counted in the log line because the hub is never shown to clients.
#define HOST_CHANNELS       8

typedef struct {
    usbh_device_t pub;          // pub.addr == 0: slot free
    bool gone;                  // unplugged, waiting to be closed
    bool exported;              // reserved by a network client
    usbh_gone_cb_t gone_cb;
    void *gone_arg;
} slot_t;

static const char *TAG = "usbh";

static usb_host_client_handle_t s_client;
static SemaphoreHandle_t s_lock;            // guards s_slots
static slot_t s_slots[USBH_MAX_DEVICES];
static uint8_t s_new_addrs[USBH_MAX_DEVICES];
static int s_new_count;

// "1-1" for the device on the root port, "1-1.3" for port 3 of that hub: the
// naming Linux uses, and what a USB/IP client asks for.
//
// espressif/usb 1.6.1 never fills in the parent handle (hub.c, "TODO: IDF-10023"),
// only the parent's port number, which is 0 on the root port. So this is right
// for one hub level only: a device behind a second hub would get the same name
// as a first-level device on the same port number.
static void bus_path(const usb_device_info_t *info, char *buf, size_t len)
{
    if (info->parent.port_num == 0) {
        snprintf(buf, len, "1-1");
    } else {
        snprintf(buf, len, "1-1.%d", info->parent.port_num);
    }
}

static void str_desc_to_ascii(const usb_str_desc_t *desc, char *buf, size_t len)
{
    buf[0] = '\0';
    if (desc == NULL || desc->bLength < 2) {
        return;
    }
    size_t chars = (desc->bLength - 2) / 2;
    size_t i = 0;
    for (; i < chars && i + 1 < len; i++) {
        uint16_t c = desc->wData[i];
        buf[i] = (c >= 0x20 && c < 0x7f) ? (char)c : '?';
    }
    buf[i] = '\0';
}

// Call with s_lock held.
static void log_totals(void)
{
    int devices = 0, pipes = 0;
    for (int i = 0; i < USBH_MAX_DEVICES; i++) {
        if (s_slots[i].pub.addr) {
            devices++;
            pipes += 1 + s_slots[i].pub.num_endpoints;
        }
    }
    ESP_LOGI(TAG, "%d device(s) present, %d of %d channels if all are exported",
             devices, pipes, HOST_CHANNELS);
}

static void open_device(uint8_t addr)
{
    usbh_device_t dev = { 0 };
    esp_err_t err = usb_host_device_open(s_client, addr, &dev.hdl);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "open address %d failed: %s", addr, esp_err_to_name(err));
        return;
    }

    usb_device_info_t info;
    const usb_device_desc_t *dd;
    const usb_config_desc_t *cd;
    if (usb_host_device_info(dev.hdl, &info) != ESP_OK ||
            usb_host_get_device_descriptor(dev.hdl, &dd) != ESP_OK ||
            usb_host_get_active_config_descriptor(dev.hdl, &cd) != ESP_OK) {
        ESP_LOGW(TAG, "address %d: could not read descriptors", addr);
        usb_host_device_close(s_client, dev.hdl);
        return;
    }

    dev.addr = addr;
    dev.speed = info.speed;
    dev.desc = *dd;
    dev.config_value = info.bConfigurationValue;
    bus_path(&info, dev.busid, sizeof(dev.busid));

    char mfr[32], product[48];
    str_desc_to_ascii(info.str_desc_manufacturer, mfr, sizeof(mfr));
    str_desc_to_ascii(info.str_desc_product, product, sizeof(product));
    static const char *const speeds[] = { "low", "full", "high" };
    ESP_LOGI(TAG, "+ %s addr %d %s-speed %04x:%04x class %02x \"%s\" \"%s\"",
             dev.busid, addr, info.speed < 3 ? speeds[info.speed] : "?",
             dd->idVendor, dd->idProduct, dd->bDeviceClass, mfr, product);

    // Walk the configuration descriptor. Only alternate setting 0 of each
    // interface is recorded: that is what gets claimed on export.
    static const char *const types[] = { "control", "isoc", "bulk", "interrupt" };
    bool alt0 = false;
    const uint8_t *p = (const uint8_t *)cd;
    const uint8_t *end = p + cd->wTotalLength;
    while (p + 2 <= end && p[0] >= 2 && p + p[0] <= end) {
        if (p[1] == USB_B_DESCRIPTOR_TYPE_INTERFACE) {
            const usb_intf_desc_t *id = (const usb_intf_desc_t *)p;
            alt0 = id->bAlternateSetting == 0;
            ESP_LOGI(TAG, "    interface %d alt %d class %02x/%02x/%02x",
                     id->bInterfaceNumber, id->bAlternateSetting, id->bInterfaceClass,
                     id->bInterfaceSubClass, id->bInterfaceProtocol);
            if (alt0 && dev.num_interfaces < USBH_MAX_INTERFACES) {
                dev.intf[dev.num_interfaces].number = id->bInterfaceNumber;
                dev.intf[dev.num_interfaces].cls = id->bInterfaceClass;
                dev.intf[dev.num_interfaces].sub = id->bInterfaceSubClass;
                dev.intf[dev.num_interfaces].proto = id->bInterfaceProtocol;
                dev.num_interfaces++;
            }
        } else if (p[1] == USB_B_DESCRIPTOR_TYPE_ENDPOINT) {
            const usb_ep_desc_t *ed = (const usb_ep_desc_t *)p;
            ESP_LOGI(TAG, "      endpoint %02x %s %s maxpkt %d interval %d",
                     ed->bEndpointAddress, types[ed->bmAttributes & 0x3],
                     (ed->bEndpointAddress & 0x80) ? "in" : "out",
                     ed->wMaxPacketSize & 0x7ff, ed->bInterval);
            if (alt0 && dev.num_endpoints < USBH_MAX_ENDPOINTS) {
                usbh_endpoint_t *ep = &dev.ep[dev.num_endpoints++];
                ep->addr = ed->bEndpointAddress;
                ep->type = ed->bmAttributes & 0x3;
                ep->mps = ed->wMaxPacketSize & 0x7ff;
                ep->interval = ed->bInterval;
            }
        }
        p += p[0];
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    slot_t *slot = NULL;
    for (int i = 0; i < USBH_MAX_DEVICES; i++) {
        if (s_slots[i].pub.addr == 0) {
            slot = &s_slots[i];
            break;
        }
    }
    if (slot) {
        memset(slot, 0, sizeof(*slot));
        slot->pub = dev;
        log_totals();
    }
    xSemaphoreGive(s_lock);

    if (slot == NULL) {
        ESP_LOGW(TAG, "no free slot for device at address %d", addr);
        usb_host_device_close(s_client, dev.hdl);
    }
}

// An unplugged device is closed here, but only once no network client holds it.
static void close_gone_devices(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < USBH_MAX_DEVICES; i++) {
        slot_t *slot = &s_slots[i];
        if (slot->pub.addr && slot->gone && !slot->exported) {
            ESP_LOGI(TAG, "- %s addr %d removed", slot->pub.busid, slot->pub.addr);
            usb_host_device_close(s_client, slot->pub.hdl);
            memset(slot, 0, sizeof(*slot));
            log_totals();
        }
    }
    xSemaphoreGive(s_lock);
}

// Runs inside usb_host_client_handle_events(), so on the client task.
static void client_event_cb(const usb_host_client_event_msg_t *msg, void *arg)
{
    switch (msg->event) {
    case USB_HOST_CLIENT_EVENT_NEW_DEV:
        if (s_new_count < USBH_MAX_DEVICES) {
            s_new_addrs[s_new_count++] = msg->new_dev.address;
        }
        break;
    case USB_HOST_CLIENT_EVENT_DEV_GONE:
        xSemaphoreTake(s_lock, portMAX_DELAY);
        for (int i = 0; i < USBH_MAX_DEVICES; i++) {
            slot_t *slot = &s_slots[i];
            if (slot->pub.addr && slot->pub.hdl == msg->dev_gone.dev_hdl) {
                slot->gone = true;
                if (slot->exported && slot->gone_cb) {
                    slot->gone_cb(slot->gone_arg);
                }
            }
        }
        xSemaphoreGive(s_lock);
        break;
    default:
        break;
    }
}

static void client_task(void *arg)
{
    const usb_host_client_config_t config = {
        .is_synchronous = false,
        .max_num_event_msg = 8,
        .async = {
            .client_event_callback = client_event_cb,
            .callback_arg = NULL,
        },
    };
    ESP_ERROR_CHECK(usb_host_client_register(&config, &s_client));
    xTaskNotifyGive((TaskHandle_t)arg);
    ESP_LOGI(TAG, "waiting for devices");

    while (1) {
        usb_host_client_handle_events(s_client, portMAX_DELAY);
        close_gone_devices();
        for (int i = 0; i < s_new_count; i++) {
            open_device(s_new_addrs[i]);
        }
        s_new_count = 0;
    }
}

// Runs on the host task for every device just before it is configured.
//
// Only the hub on the root port is wanted. A hub behind it (the rig's hub is two
// chips in cascade) would take two more of the eight channels and its devices
// could not be told apart from first-level ones (see bus_path). Rejecting it
// here makes the stack disable that port and free the device, channel included.
//
// The callback is not told where the device sits, so: a hub that shows up
// while other devices already exist cannot be the root one.
static bool enum_filter_cb(const usb_device_desc_t *desc, uint8_t *config_value)
{
    *config_value = 1;
    if (desc->bDeviceClass != USB_CLASS_HUB) {
        return true;
    }
    uint8_t addrs[USBH_MAX_DEVICES + 2];
    int count = 0;
    usb_host_device_addr_list_fill(sizeof(addrs), addrs, &count);
    if (count > 1) {
        ESP_LOGW(TAG, "ignoring a hub behind the hub (%04x:%04x); its ports are not usable",
                 desc->idVendor, desc->idProduct);
        return false;
    }
    return true;
}

static void host_task(void *arg)
{
    const usb_host_config_t config = {
        .skip_phy_setup = false,
        .intr_flags = ESP_INTR_FLAG_LOWMED,
        .enum_filter_cb = enum_filter_cb,
        .peripheral_map = BIT0,
    };
    ESP_ERROR_CHECK(usb_host_install(&config));
    xTaskNotifyGive((TaskHandle_t)arg);

    while (1) {
        uint32_t flags;
        usb_host_lib_handle_events(portMAX_DELAY, &flags);
    }
}

void usbh_start(void)
{
    s_lock = xSemaphoreCreateMutex();
    xTaskCreatePinnedToCore(host_task, "usb_host", 4096, xTaskGetCurrentTaskHandle(),
                            HOST_TASK_PRIO, NULL, USB_CORE);
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
    xTaskCreatePinnedToCore(client_task, "usb_client", 6144, xTaskGetCurrentTaskHandle(),
                            CLIENT_TASK_PRIO, NULL, USB_CORE);
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
}

usb_host_client_handle_t usbh_client(void)
{
    return s_client;
}

int usbh_list(usbh_device_t *out, int max)
{
    int n = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < USBH_MAX_DEVICES && n < max; i++) {
        if (s_slots[i].pub.addr && !s_slots[i].gone) {
            out[n++] = s_slots[i].pub;
        }
    }
    xSemaphoreGive(s_lock);
    return n;
}

esp_err_t usbh_export(const char *busid, usbh_gone_cb_t gone_cb, void *arg, usbh_device_t *out)
{
    esp_err_t err = ESP_ERR_NOT_FOUND;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < USBH_MAX_DEVICES; i++) {
        slot_t *slot = &s_slots[i];
        if (slot->pub.addr == 0 || slot->gone || strcmp(slot->pub.busid, busid) != 0) {
            continue;
        }
        if (slot->exported) {
            err = ESP_ERR_INVALID_STATE;
            break;
        }
        // Claiming an interface opens its endpoints, one channel each.
        err = ESP_OK;
        int claimed = 0;
        for (; claimed < slot->pub.num_interfaces; claimed++) {
            err = usb_host_interface_claim(s_client, slot->pub.hdl, slot->pub.intf[claimed].number, 0);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "%s: claiming interface %d failed: %s", busid,
                         slot->pub.intf[claimed].number, esp_err_to_name(err));
                break;
            }
        }
        if (err != ESP_OK) {
            while (claimed-- > 0) {
                usb_host_interface_release(s_client, slot->pub.hdl, slot->pub.intf[claimed].number);
            }
            break;
        }
        slot->exported = true;
        slot->gone_cb = gone_cb;
        slot->gone_arg = arg;
        *out = slot->pub;
        break;
    }
    xSemaphoreGive(s_lock);
    return err;
}

void usbh_unexport(const usbh_device_t *dev)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < USBH_MAX_DEVICES; i++) {
        slot_t *slot = &s_slots[i];
        if (slot->pub.addr == dev->addr && slot->pub.hdl == dev->hdl && slot->exported) {
            for (int k = 0; k < slot->pub.num_interfaces; k++) {
                usb_host_interface_release(s_client, slot->pub.hdl, slot->pub.intf[k].number);
            }
            slot->exported = false;
            slot->gone_cb = NULL;
        }
    }
    xSemaphoreGive(s_lock);
    // If it was unplugged meanwhile, let the client task close it now.
    usb_host_client_unblock(s_client);
}
