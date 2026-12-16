#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_attr.h"
#include "esp_cpu.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "hal/usb_dwc_hal.h"
#include "usb/usb_host.h"
#include "hcd.h"

#include "usbh.h"

// Network tasks stay on core 0 (the ESP-IDF default); everything USB runs here.
// Priorities sit above session RX/TX tasks so USB events and transfer callbacks
// preempt socket work immediately on every 1 ms USB frame.
#define USB_CORE            1
#define HOST_TASK_PRIO      21
#define CLIENT_TASK_PRIO    20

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

// ------------------------------------------------ stack workarounds (1.6.1)
//
// Two gaps in espressif/usb 1.6.1 + ESP32-S3 DWC2 HAL, bridged via linker
// --wrap so managed_components/ and ESP-IDF stay unmodified:
//   1. usb_host_endpoint_halt/flush/clear reject EP0 (check_ep_addr >= 1), so
//      we track each device's default HCD pipe to cancel hung control URBs.
//   2. Activating an interrupt channel across a 1 ms frame boundary can stall
//      the ESP32-S3 DWC2 controller (espressif/esp-usb#627); wait out the
//      +/-20 us window around the boundary before enabling the channel.

#define EP0_PIPE_SLOTS (USBH_MAX_DEVICES + 4)

typedef struct {
    usb_device_handle_t dev_hdl;
    hcd_pipe_handle_t pipe_hdl;
} ep0_pipe_entry_t;

static portMUX_TYPE s_ep0_mux = portMUX_INITIALIZER_UNLOCKED;
static ep0_pipe_entry_t s_ep0_pipes[EP0_PIPE_SLOTS];

static volatile uint32_t s_frame_guard_waits;
static volatile uint32_t s_frame_guard_timeouts;
static volatile uint32_t s_chan_activates;
static volatile uint32_t s_host_loops;
static volatile uint32_t s_client_loops;

extern esp_err_t __real_hcd_pipe_alloc(hcd_port_handle_t port_hdl,
                                       const hcd_pipe_config_t *pipe_config,
                                       hcd_pipe_handle_t *pipe_hdl);
extern esp_err_t __real_hcd_pipe_free(hcd_pipe_handle_t pipe_hdl);

esp_err_t __wrap_hcd_pipe_alloc(hcd_port_handle_t port_hdl,
                                const hcd_pipe_config_t *pipe_config,
                                hcd_pipe_handle_t *pipe_hdl)
{
    esp_err_t err = __real_hcd_pipe_alloc(port_hdl, pipe_config, pipe_hdl);
    if (err == ESP_OK && pipe_config != NULL && pipe_config->ep_desc == NULL &&
            pipe_config->context != NULL && pipe_hdl != NULL && *pipe_hdl != NULL) {
        portENTER_CRITICAL(&s_ep0_mux);
        for (int i = 0; i < EP0_PIPE_SLOTS; i++) {
            if (s_ep0_pipes[i].pipe_hdl == NULL) {
                s_ep0_pipes[i].dev_hdl = (usb_device_handle_t)pipe_config->context;
                s_ep0_pipes[i].pipe_hdl = *pipe_hdl;
                break;
            }
        }
        portEXIT_CRITICAL(&s_ep0_mux);
    }
    return err;
}

esp_err_t __wrap_hcd_pipe_free(hcd_pipe_handle_t pipe_hdl)
{
    if (pipe_hdl != NULL) {
        portENTER_CRITICAL(&s_ep0_mux);
        for (int i = 0; i < EP0_PIPE_SLOTS; i++) {
            if (s_ep0_pipes[i].pipe_hdl == pipe_hdl) {
                s_ep0_pipes[i].dev_hdl = NULL;
                s_ep0_pipes[i].pipe_hdl = NULL;
                break;
            }
        }
        portEXIT_CRITICAL(&s_ep0_mux);
    }
    return __real_hcd_pipe_free(pipe_hdl);
}

// Waits in IRAM until HFNUM.FRREM is outside the [~83 us pre-SOF, 25 us post-SOF]
// hazard window where a 64-byte full-speed transaction (~55 us) or SOF periodic
// frame-list / qTD prefetch overlaps channel enable/disable on ESP32-S3 DWC2.
static inline void IRAM_ATTR dwc2_wait_safe_frame_window(void)
{
    usb_dwc_dev_t *hw = USB_DWC_LL_GET_HW(0);
    uint32_t hfir = hw->hfir_reg.frint;
    if (hfir < 100u) {
        return;
    }
    uint32_t lo = hfir / 12u;               // ~83.3 us before SOF (4000 ticks @ 48 MHz)
    uint32_t hi = hfir - (hfir / 40u);      // 25.0 us after SOF  (46800 ticks @ 48 MHz)
    uint32_t frrem = usb_dwc_ll_hfnum_get_frame_time_rem(hw);
    if (frrem < lo || frrem > hi) {
        s_frame_guard_waits++;
        uint32_t start = esp_cpu_get_cycle_count();
        const uint32_t max_cycles = (uint32_t)CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ * 140u;
        uint32_t iter = 0;
        while (frrem < lo || frrem > hi) {
            if ((uint32_t)(esp_cpu_get_cycle_count() - start) >= max_cycles || ++iter >= 4096u) {
                s_frame_guard_timeouts++;
                break;
            }
            frrem = usb_dwc_ll_hfnum_get_frame_time_rem(hw);
        }
    }
}

void IRAM_ATTR __wrap_usb_dwc_hal_chan_activate(usb_dwc_hal_chan_t *chan_obj,
                                                void *xfer_desc_list,
                                                int desc_list_len,
                                                int start_idx)
{
    HAL_ASSERT(!chan_obj->flags.active);
    usb_dwc_ll_hctsiz_set_dopng(chan_obj->regs, false);
    usb_dwc_ll_hcdma_set_qtd_list_addr(chan_obj->regs, xfer_desc_list, start_idx);
    usb_dwc_ll_hctsiz_set_qtd_list_len(chan_obj->regs, desc_list_len);

    // Guard ALL channel types (CTRL, BULK, INTR, ISOC) completely in IRAM
    // immediately before setting HCCHAR.ChEna = 1 (zero flash calls in between).
    dwc2_wait_safe_frame_window();

    usb_dwc_ll_hcchar_enable_chan(chan_obj->regs);
    chan_obj->flags.active = 1;
    s_chan_activates++;
}

bool IRAM_ATTR __wrap_usb_dwc_hal_chan_request_halt(usb_dwc_hal_chan_t *chan_obj)
{
    if (chan_obj->flags.active) {
        dwc2_wait_safe_frame_window();
        usb_dwc_ll_hcchar_disable_chan(chan_obj->regs);
        chan_obj->flags.halt_requested = 1;
        return false;
    }
    return true;
}

esp_err_t usbh_cancel_ep0(usb_device_handle_t dev_hdl)
{
    hcd_pipe_handle_t pipe_hdl = NULL;
    portENTER_CRITICAL(&s_ep0_mux);
    for (int i = 0; i < EP0_PIPE_SLOTS; i++) {
        if (s_ep0_pipes[i].dev_hdl == dev_hdl && s_ep0_pipes[i].pipe_hdl != NULL) {
            pipe_hdl = s_ep0_pipes[i].pipe_hdl;
            break;
        }
    }
    portEXIT_CRITICAL(&s_ep0_mux);

    if (pipe_hdl == NULL) {
        return ESP_ERR_NOT_FOUND;
    }

    esp_err_t err = hcd_pipe_command(pipe_hdl, HCD_PIPE_CMD_HALT);
    if (err == ESP_OK) {
        hcd_pipe_command(pipe_hdl, HCD_PIPE_CMD_FLUSH);
        err = hcd_pipe_command(pipe_hdl, HCD_PIPE_CMD_CLEAR);
    }
    return err;
}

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
        usb_host_client_handle_events(s_client, pdMS_TO_TICKS(1000));
        s_client_loops++;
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
        usb_host_lib_handle_events(pdMS_TO_TICKS(1000), &flags);
        s_host_loops++;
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
    ESP_LOGI(TAG, "frame guard: %u waits, %u timeouts",
             (unsigned)s_frame_guard_waits, (unsigned)s_frame_guard_timeouts);
    // If it was unplugged meanwhile, let the client task close it now.
    usb_host_client_unblock(s_client);
}

void usbh_dump_debug(const char *reason)
{
    usb_dwc_dev_t *hw = USB_DWC_LL_GET_HW(0);
    const volatile uint32_t *raw = (const volatile uint32_t *)hw;
    uint32_t hfnum1 = hw->hfnum_reg.val;
    esp_rom_delay_us(250);
    uint32_t hfnum2 = hw->hfnum_reg.val;

    ESP_LOGE(TAG, "DWC2 DUMP (%s): host_loops=%u client_loops=%u activates=%u guard=%u/%u",
             reason ? reason : "?",
             (unsigned)s_host_loops, (unsigned)s_client_loops,
             (unsigned)s_chan_activates,
             (unsigned)s_frame_guard_waits, (unsigned)s_frame_guard_timeouts);
    ESP_LOGE(TAG, "  GAHBCFG=%08lx GUSBCFG=%08lx GRSTCTL=%08lx PCGCCTL=%08lx",
             (unsigned long)hw->gahbcfg_reg.val, (unsigned long)hw->gusbcfg_reg.val,
             (unsigned long)hw->grstctl_reg.val, (unsigned long)hw->pcgcctl_reg.val);
    ESP_LOGE(TAG, "  GINTSTS=%08lx GINTMSK=%08lx HAINT=%08lx HAINTMSK=%08lx",
             (unsigned long)hw->gintsts_reg.val, (unsigned long)hw->gintmsk_reg.val,
             (unsigned long)hw->haint_reg.val, (unsigned long)hw->haintmsk_reg.val);
    ESP_LOGE(TAG, "  GRXSTSR=%08lx GRXFSIZ=%08lx GNPTXFSIZ=%08lx GNPTXSTS=%08lx HPTXFSIZ=%08lx HPTXSTS=%08lx",
             (unsigned long)raw[0x01c / 4], (unsigned long)hw->grxfsiz_reg.val,
             (unsigned long)hw->gnptxfsiz_reg.val, (unsigned long)raw[0x02c / 4],
             (unsigned long)raw[0x100 / 4], (unsigned long)hw->hptxsts_reg.val);
    ESP_LOGE(TAG, "  HCFG=%08lx HFIR=%08lx HFNUM=%08lx->%08lx HPRT=%08lx HFLBADDR=%08lx",
             (unsigned long)hw->hcfg_reg.val, (unsigned long)hw->hfir_reg.val,
             (unsigned long)hfnum1, (unsigned long)hfnum2,
             (unsigned long)hw->hprt_reg.val, (unsigned long)hw->hflbaddr_reg.val);

    for (int i = 0; i < HOST_CHANNELS; i++) {
        const volatile usb_dwc_host_chan_regs_t *ch = &hw->host_chans[i];
        uint32_t hcchar = ch->hcchar_reg.val;
        uint32_t hcint = ch->hcint_reg.val;
        uint32_t hcintmsk = ch->hcintmsk_reg.val;
        uint32_t hctsiz = ch->hctsiz_reg.val;
        uint32_t hcdma = ch->hcdma_reg.val;
        uint32_t hcdmab = ch->hcdmab_reg.val;
        uint32_t base = hcdma & 0xFFFFFE00u;
        uint32_t idx = (hcdma >> 3) & 0x3Fu;
        uint32_t qtd_cur = 0, qtd0 = 0;
        if (base >= 0x3FC80000u && base < 0x3FD00000u) {
            const volatile usb_dwc_ll_dma_qtd_t *qtds = (const volatile usb_dwc_ll_dma_qtd_t *)(uintptr_t)base;
            qtd0 = qtds[0].buffer_status_val;
            qtd_cur = qtds[idx].buffer_status_val;
        }
        ESP_LOGE(TAG, "  CH%d: CHAR=%08lx INT=%08lx/%08lx TSIZ=%08lx DMA=%08lx(idx=%u q0=%08lx qc=%08lx) DMAB=%08lx",
                 i, (unsigned long)hcchar, (unsigned long)hcint, (unsigned long)hcintmsk,
                 (unsigned long)hctsiz, (unsigned long)hcdma, (unsigned)idx,
                 (unsigned long)qtd0, (unsigned long)qtd_cur, (unsigned long)hcdmab);
    }
}
