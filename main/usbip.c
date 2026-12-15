// USB/IP server: the side Linux calls the "stub". Protocol reference:
// https://docs.kernel.org/usb/usbip_protocol.html (version 1.1.1, big-endian).
//
// One TCP connection either lists the devices and closes, or imports one device
// and then carries that device's transfers ("URBs") until either side drops it.

#include <stdlib.h>
#include <string.h>
#include <sys/param.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "lwip/sockets.h"
#include "usb/usb_host.h"

#include "usbh.h"
#include "usbip.h"

#define USBIP_PORT          3240
#define USBIP_VERSION       0x0111

#define OP_REQ_DEVLIST      0x8005
#define OP_REP_DEVLIST      0x0005
#define OP_REQ_IMPORT       0x8003
#define OP_REP_IMPORT       0x0003

#define CMD_SUBMIT          1
#define CMD_UNLINK          2
#define RET_SUBMIT          3
#define RET_UNLINK          4

#define DIR_IN              1
#define URB_ZERO_PACKET     0x0040

// The client is Linux or a Linux-derived driver: statuses are Linux errno values.
#define LINUX_EPIPE         32      // endpoint stalled
#define LINUX_ENODEV        19
#define LINUX_EPROTO        71
#define LINUX_EOVERFLOW     75
#define LINUX_ECONNRESET    104     // transfer was unlinked
#define LINUX_ETIMEDOUT     110

#define CTRL_MAX_DATA       4096            // largest control data stage accepted
#define URB_MAX_DATA        (1024 * 1024)   // largest transfer accepted from a client
// The ESP32-S3 controller moves at most 127 packets in one transfer, so a
// longer URB is carried out as several transfers ("chunks") in a row.
#define CHUNK_MAX_PACKETS   127
#define INTR_CHUNK_PACKETS  16

// How often each attached device's transfer counts are logged.
#define STATS_PERIOD_S      5

#define SESSION_CORE        1
#define SESSION_TASK_PRIO   5
#define LISTEN_TASK_PRIO    4

typedef struct __attribute__((packed)) {
    uint16_t version;
    uint16_t code;
    uint32_t status;
} op_header_t;

typedef struct __attribute__((packed)) {
    char path[256];
    char busid[32];
    uint32_t busnum;
    uint32_t devnum;
    uint32_t speed;
    uint16_t idVendor;
    uint16_t idProduct;
    uint16_t bcdDevice;
    uint8_t bDeviceClass;
    uint8_t bDeviceSubClass;
    uint8_t bDeviceProtocol;
    uint8_t bConfigurationValue;
    uint8_t bNumConfigurations;
    uint8_t bNumInterfaces;
} wire_device_t;

typedef struct __attribute__((packed)) {
    uint32_t command;
    uint32_t seqnum;
    uint32_t devid;
    uint32_t direction;
    uint32_t ep;
    union {
        struct __attribute__((packed)) {
            uint32_t transfer_flags;
            int32_t transfer_buffer_length;
            int32_t start_frame;
            int32_t number_of_packets;
            int32_t interval;
            uint8_t setup[8];
        } submit;
        struct __attribute__((packed)) {
            int32_t status;
            int32_t actual_length;
            int32_t start_frame;
            int32_t number_of_packets;
            int32_t error_count;
            uint8_t pad[8];
        } ret;
        struct __attribute__((packed)) {
            uint32_t seqnum;
            uint8_t pad[24];
        } unlink;
        struct __attribute__((packed)) {
            int32_t status;
            uint8_t pad[24];
        } ret_unlink;
    };
} wire_hdr_t;

_Static_assert(sizeof(op_header_t) == 8, "op header");
_Static_assert(sizeof(wire_device_t) == 312, "device record");
_Static_assert(sizeof(wire_hdr_t) == 48, "URB header");

#define HDR sizeof(wire_hdr_t)

// One transfer requested by the client. `buf` starts with room for the reply
// header so the reply and its data leave in a single send().
typedef struct urb {
    struct urb *next;
    uint32_t seqnum;
    uint32_t unlink_seqnum;
    uint32_t flags;
    uint32_t length;        // bytes requested
    uint32_t done;          // bytes moved so far
    int status;
    bool in;
    bool unlinked;          // client cancelled it; answer with RET_UNLINK
    uint8_t clear_halt_ep;  // set on ClearFeature(ENDPOINT_HALT): endpoint to resync afterwards
    uint8_t setup[8];
    uint8_t buf[];          // reply header, then data
} urb_t;

struct session;

// One endpoint of the imported device. Only one URB is in flight per endpoint,
// so chunks of different URBs can never interleave; the rest wait in a queue.
typedef struct {
    struct session *sess;
    uint8_t addr;           // 0 = control endpoint
    uint8_t type;
    uint16_t mps;
    uint32_t chunk;         // most bytes moved by one transfer
    usb_transfer_t *xfer;   // reused for every chunk
    urb_t *active;
    urb_t *head, *tail;
    uint32_t n_ok, n_failed;            // URBs answered, for the periodic log
    uint32_t logged_ok, logged_failed;
} endpoint_t;

typedef struct session {
    int sock;
    usbh_device_t dev;
    SemaphoreHandle_t lock;     // endpoints and in_flight
    SemaphoreHandle_t tx_lock;  // socket writes
    endpoint_t ep[1 + USBH_MAX_ENDPOINTS];
    int num_eps;
    int in_flight;              // transfers handed to the USB stack
    uint32_t n_unlinked, logged_unlinked;
    volatile bool dead;
} session_t;

static session_t *s_sessions[USBH_MAX_DEVICES];
static SemaphoreHandle_t s_sessions_lock;

static const char *TAG = "usbip";

static bool recv_all(int sock, void *buf, size_t len)
{
    uint8_t *p = buf;
    while (len) {
        int n = recv(sock, p, len, 0);
        if (n <= 0) {
            return false;
        }
        p += n;
        len -= n;
    }
    return true;
}

static bool send_all(int sock, const void *buf, size_t len)
{
    const uint8_t *p = buf;
    while (len) {
        int n = send(sock, p, len, 0);
        if (n <= 0) {
            return false;
        }
        p += n;
        len -= n;
    }
    return true;
}

static uint32_t round_up(uint32_t n, uint32_t mps)
{
    return (n + mps - 1) / mps * mps;
}

// ---------------------------------------------------------------- device list

static void fill_wire_device(wire_device_t *w, const usbh_device_t *dev)
{
    // USB/IP speed codes: 1 low, 2 full, 3 high.
    static const uint32_t speeds[] = { 1, 2, 3 };
    memset(w, 0, sizeof(*w));
    snprintf(w->path, sizeof(w->path), "/sys/devices/esp-ipusb/%s", dev->busid);
    snprintf(w->busid, sizeof(w->busid), "%s", dev->busid);
    w->busnum = htonl(1);
    w->devnum = htonl(dev->addr);
    w->speed = htonl(dev->speed < 3 ? speeds[dev->speed] : 0);
    w->idVendor = htons(dev->desc.idVendor);
    w->idProduct = htons(dev->desc.idProduct);
    w->bcdDevice = htons(dev->desc.bcdDevice);
    w->bDeviceClass = dev->desc.bDeviceClass;
    w->bDeviceSubClass = dev->desc.bDeviceSubClass;
    w->bDeviceProtocol = dev->desc.bDeviceProtocol;
    w->bConfigurationValue = dev->config_value;
    w->bNumConfigurations = dev->desc.bNumConfigurations;
    w->bNumInterfaces = dev->num_interfaces;
}

static void reply_devlist(int sock)
{
    usbh_device_t *devs = malloc(USBH_MAX_DEVICES * sizeof(usbh_device_t));
    size_t cap = sizeof(op_header_t) + 4 +
                 USBH_MAX_DEVICES * (sizeof(wire_device_t) + 4 * USBH_MAX_INTERFACES);
    uint8_t *buf = malloc(cap);
    if (devs && buf) {
        int n = usbh_list(devs, USBH_MAX_DEVICES);
        uint8_t *p = buf;
        op_header_t op = { htons(USBIP_VERSION), htons(OP_REP_DEVLIST), 0 };
        memcpy(p, &op, sizeof(op));
        p += sizeof(op);
        uint32_t count = htonl(n);
        memcpy(p, &count, 4);
        p += 4;
        for (int i = 0; i < n; i++) {
            fill_wire_device((wire_device_t *)p, &devs[i]);
            p += sizeof(wire_device_t);
            for (int k = 0; k < devs[i].num_interfaces; k++) {
                *p++ = devs[i].intf[k].cls;
                *p++ = devs[i].intf[k].sub;
                *p++ = devs[i].intf[k].proto;
                *p++ = 0;
            }
        }
        send_all(sock, buf, p - buf);
    }
    free(buf);
    free(devs);
}

// ------------------------------------------------------------------- replies

static void session_kill(session_t *s)
{
    s->dead = true;
    shutdown(s->sock, SHUT_RDWR);   // wakes the session task out of recv()
}

static void session_send(session_t *s, const void *buf, size_t len)
{
    xSemaphoreTake(s->tx_lock, portMAX_DELAY);
    if (!s->dead && !send_all(s->sock, buf, len)) {
        session_kill(s);
    }
    xSemaphoreGive(s->tx_lock);
}

// Answers a URB and frees it. Never call with s->lock held: send() can block.
static void urb_reply(session_t *s, urb_t *urb)
{
    wire_hdr_t *h = (wire_hdr_t *)urb->buf;
    size_t len = HDR;
    memset(h, 0, HDR);
    if (urb->unlinked) {
        h->command = htonl(RET_UNLINK);
        h->seqnum = htonl(urb->unlink_seqnum);
        h->ret_unlink.status = htonl(-LINUX_ECONNRESET);
    } else {
        h->command = htonl(RET_SUBMIT);
        h->seqnum = htonl(urb->seqnum);
        h->ret.status = htonl(urb->status);
        h->ret.actual_length = htonl(urb->done);
        if (urb->in) {
            len += urb->done;
        }
    }
    session_send(s, urb->buf, len);
    free(urb);
}

static void reply_list(session_t *s, urb_t *list)
{
    while (list) {
        urb_t *next = list->next;
        urb_reply(s, list);
        list = next;
    }
}

// ----------------------------------------------------------------- transfers

// Submits the next chunk of the endpoint's active URB. Call with s->lock held.
static esp_err_t ep_submit(endpoint_t *ep)
{
    session_t *s = ep->sess;
    urb_t *urb = ep->active;
    usb_transfer_t *t = ep->xfer;
    const uint8_t *data = urb->buf + HDR;
    esp_err_t err;

    t->flags = 0;
    if (ep->addr == 0) {
        uint16_t wlen = urb->setup[6] | (urb->setup[7] << 8);
        memcpy(t->data_buffer, urb->setup, 8);
        if (urb->setup[0] & 0x80) {
            t->num_bytes = 8 + round_up(wlen, ep->mps);
        } else {
            memcpy(t->data_buffer + 8, data, wlen);
            t->num_bytes = 8 + wlen;
        }
        err = usb_host_transfer_submit_control(usbh_client(), t);
    } else {
        uint32_t n = MIN(urb->length - urb->done, ep->chunk);
        if (urb->in) {
            // The stack wants IN sizes in whole packets.
            t->num_bytes = n ? round_up(n, ep->mps) : ep->mps;
        } else {
            memcpy(t->data_buffer, data + urb->done, n);
            t->num_bytes = n;
            if ((urb->flags & URB_ZERO_PACKET) && urb->done + n == urb->length) {
                t->flags = USB_TRANSFER_FLAG_ZERO_PACK;
            }
        }
        err = usb_host_transfer_submit(t);
    }
    if (err == ESP_OK) {
        s->in_flight++;
    }
    return err;
}

// Starts queued URBs until one is in flight. URBs that cannot start are added
// to `failed` for the caller to answer. Call with s->lock held.
static void ep_start_next(endpoint_t *ep, urb_t ***failed)
{
    session_t *s = ep->sess;
    while (!s->dead && ep->active == NULL && ep->head) {
        urb_t *urb = ep->head;
        ep->head = urb->next;
        if (ep->head == NULL) {
            ep->tail = NULL;
        }
        urb->next = NULL;
        ep->active = urb;
        if (ep_submit(ep) == ESP_OK) {
            return;
        }
        ep->active = NULL;
        urb->status = -LINUX_EPIPE;
        **failed = urb;
        *failed = &urb->next;
    }
}

// After ClearFeature(ENDPOINT_HALT) the device restarts that endpoint's data
// toggle at DATA0; the host side has to follow or the next packet is dropped.
// Call with s->lock held.
static void resync_endpoint(session_t *s, uint8_t addr)
{
    for (int i = 1; i < s->num_eps; i++) {
        if (s->ep[i].addr == addr) {
            usb_host_endpoint_halt(s->dev.hdl, addr);   // fails if already halted: fine
            usb_host_endpoint_flush(s->dev.hdl, addr);
            usb_host_endpoint_reset_data_toggle(s->dev.hdl, addr);
            usb_host_endpoint_clear(s->dev.hdl, addr);
            return;
        }
    }
}

// Runs on the USB client task when a chunk finishes.
static void xfer_cb(usb_transfer_t *t)
{
    endpoint_t *ep = t->context;
    session_t *s = ep->sess;
    urb_t *finished = NULL;
    urb_t **tail = &finished;

    xSemaphoreTake(s->lock, portMAX_DELAY);
    s->in_flight--;
    urb_t *urb = ep->active;
    uint8_t *data = urb->buf + HDR;
    bool more = false;
    int status = 0;

    switch (t->status) {
    case USB_TRANSFER_STATUS_COMPLETED:
        if (ep->addr == 0) {
            uint32_t got = t->actual_num_bytes > 8 ? t->actual_num_bytes - 8 : 0;
            got = MIN(got, urb->length);
            if (urb->in) {
                memcpy(data, t->data_buffer + 8, got);
            }
            urb->done = got;
            if (urb->clear_halt_ep) {
                resync_endpoint(s, urb->clear_halt_ep);
            }
        } else if (urb->in) {
            uint32_t got = t->actual_num_bytes;
            uint32_t room = urb->length - urb->done;
            if (got > room) {
                status = -LINUX_EOVERFLOW;
                got = room;
            }
            memcpy(data + urb->done, t->data_buffer, got);
            urb->done += got;
            // A short packet ends the URB; a full chunk means there may be more.
            more = status == 0 && t->actual_num_bytes == t->num_bytes && urb->done < urb->length;
        } else {
            urb->done += t->actual_num_bytes;
            more = t->actual_num_bytes == t->num_bytes && urb->done < urb->length;
        }
        break;
    case USB_TRANSFER_STATUS_STALL:
        status = -LINUX_EPIPE;
        break;
    case USB_TRANSFER_STATUS_CANCELED:
        status = -LINUX_ECONNRESET;
        break;
    case USB_TRANSFER_STATUS_NO_DEVICE:
        status = -LINUX_ENODEV;
        break;
    case USB_TRANSFER_STATUS_TIMED_OUT:
        status = -LINUX_ETIMEDOUT;
        break;
    case USB_TRANSFER_STATUS_OVERFLOW:
        status = -LINUX_EOVERFLOW;
        break;
    default:
        status = -LINUX_EPROTO;
        break;
    }

    // A cancel leaves the endpoint halted (see handle_unlink and session_close);
    // make it usable again.
    if (ep->addr != 0 && (urb->unlinked || t->status == USB_TRANSFER_STATUS_CANCELED)) {
        usb_host_endpoint_clear(s->dev.hdl, ep->addr);
    }

    if (more && !urb->unlinked && !s->dead) {
        if (ep_submit(ep) == ESP_OK) {
            xSemaphoreGive(s->lock);
            return;
        }
        status = -LINUX_EPIPE;
    }

    if (status == 0) {
        ep->n_ok++;
    } else if (!urb->unlinked) {
        ep->n_failed++;
    }
    urb->status = status;
    urb->next = NULL;
    *tail = urb;
    tail = &urb->next;
    ep->active = NULL;
    ep_start_next(ep, &tail);
    xSemaphoreGive(s->lock);

    reply_list(s, finished);
}

// --------------------------------------------------------- client commands

static endpoint_t *find_endpoint(session_t *s, uint32_t number, bool in)
{
    if (number == 0) {
        return &s->ep[0];
    }
    uint8_t addr = (number & 0x0f) | (in ? 0x80 : 0);
    for (int i = 1; i < s->num_eps; i++) {
        if (s->ep[i].addr == addr) {
            return &s->ep[i];
        }
    }
    return NULL;
}

// Requests the host stack has already dealt with, or that must not reach the
// device as they are. Returns true if the URB was answered here.
static bool intercept_control(session_t *s, urb_t *urb)
{
    uint8_t type = urb->setup[0], request = urb->setup[1];
    uint16_t value = urb->setup[2] | (urb->setup[3] << 8);
    uint16_t index = urb->setup[4] | (urb->setup[5] << 8);
    uint16_t length = urb->setup[6] | (urb->setup[7] << 8);

    if (type == 0x00 && request == USB_B_REQUEST_SET_CONFIGURATION) {
        // The host stack configured the device when it was plugged in, and
        // supports only that configuration.
        urb->status = value == s->dev.config_value ? 0 : -LINUX_EPIPE;
    } else if (type == 0x01 && request == USB_B_REQUEST_SET_INTERFACE) {
        // Alternate setting 0 is what was claimed. Passing the request on would
        // reset the device's data toggles behind the host stack's back.
        urb->status = value == 0 ? 0 : -LINUX_EPIPE;
    } else if (type == 0x23 && request == USB_B_REQUEST_SET_FEATURE && value == 4) {
        // A port reset addressed to the stub: nothing to do.
        urb->status = 0;
    } else if (length > CTRL_MAX_DATA || (!(type & 0x80) && urb->length < length)) {
        urb->status = -LINUX_EOVERFLOW;
    } else {
        if (type == 0x02 && request == USB_B_REQUEST_CLEAR_FEATURE && value == 0) {
            urb->clear_halt_ep = index & 0xff;
        }
        return false;
    }
    urb_reply(s, urb);
    return true;
}

// Returns false if the connection must be dropped.
static bool handle_submit(session_t *s, const wire_hdr_t *h)
{
    uint32_t length = ntohl(h->submit.transfer_buffer_length);
    bool in = ntohl(h->direction) == DIR_IN;
    int32_t packets = ntohl(h->submit.number_of_packets);
    if (length > URB_MAX_DATA || (packets != 0 && packets != -1)) {
        ESP_LOGE(TAG, "unsupported URB (length %u, %d isochronous packets)",
                 (unsigned)length, (int)packets);
        return false;
    }

    urb_t *urb = malloc(sizeof(urb_t) + HDR + length);
    if (urb == NULL) {
        ESP_LOGE(TAG, "out of memory for a %u byte URB", (unsigned)length);
        return false;
    }
    memset(urb, 0, sizeof(*urb));
    urb->seqnum = ntohl(h->seqnum);
    urb->flags = ntohl(h->submit.transfer_flags);
    urb->length = length;
    urb->in = in;
    memcpy(urb->setup, h->submit.setup, 8);
    if (!in && length && !recv_all(s->sock, urb->buf + HDR, length)) {
        free(urb);
        return false;
    }

    endpoint_t *ep = find_endpoint(s, ntohl(h->ep), in);
    if (ep == NULL) {
        urb->status = -LINUX_EPIPE;
        urb_reply(s, urb);
        return true;
    }
    if (ep->addr == 0 && intercept_control(s, urb)) {
        return true;
    }

    bool failed = false;
    xSemaphoreTake(s->lock, portMAX_DELAY);
    if (ep->active == NULL && ep->head == NULL) {
        ep->active = urb;
        if (ep_submit(ep) != ESP_OK) {
            ep->active = NULL;
            failed = true;
        }
    } else if (ep->tail) {
        ep->tail->next = urb;
        ep->tail = urb;
    } else {
        ep->head = ep->tail = urb;
    }
    xSemaphoreGive(s->lock);

    if (failed) {
        urb->status = -LINUX_EPIPE;
        urb_reply(s, urb);
    }
    return true;
}

static void handle_unlink(session_t *s, const wire_hdr_t *h)
{
    uint32_t seqnum = ntohl(h->seqnum);
    uint32_t target = ntohl(h->unlink.seqnum);
    urb_t *queued = NULL;
    bool in_flight = false;

    xSemaphoreTake(s->lock, portMAX_DELAY);
    for (int i = 0; i < s->num_eps && !queued && !in_flight; i++) {
        endpoint_t *ep = &s->ep[i];
        if (ep->active && ep->active->seqnum == target && !ep->active->unlinked) {
            // The callback answers once the stack lets go of the transfer.
            ep->active->unlinked = true;
            ep->active->unlink_seqnum = seqnum;
            s->n_unlinked++;
            if (ep->addr == 0) {
                usbh_cancel_ep0(s->dev.hdl);
            } else {
                usb_host_endpoint_halt(s->dev.hdl, ep->addr);
                usb_host_endpoint_flush(s->dev.hdl, ep->addr);
            }
            in_flight = true;
            break;
        }
        urb_t *prev = NULL;
        for (urb_t *u = ep->head; u; prev = u, u = u->next) {
            if (u->seqnum != target) {
                continue;
            }
            if (prev) {
                prev->next = u->next;
            } else {
                ep->head = u->next;
            }
            if (ep->tail == u) {
                ep->tail = prev;
            }
            queued = u;
            break;
        }
    }
    xSemaphoreGive(s->lock);

    if (in_flight) {
        return;
    }
    if (queued) {
        s->n_unlinked++;
        queued->unlinked = true;
        queued->unlink_seqnum = seqnum;
        urb_reply(s, queued);
        return;
    }
    // Already answered: tell the client there was nothing left to cancel.
    wire_hdr_t r = { 0 };
    r.command = htonl(RET_UNLINK);
    r.seqnum = htonl(seqnum);
    session_send(s, &r, sizeof(r));
}

// --------------------------------------------------------------------- stats

static void sessions_set(session_t *from, session_t *to)
{
    xSemaphoreTake(s_sessions_lock, portMAX_DELAY);
    for (int i = 0; i < USBH_MAX_DEVICES; i++) {
        if (s_sessions[i] == from) {
            s_sessions[i] = to;
            break;
        }
    }
    xSemaphoreGive(s_sessions_lock);
}

// Logs, for every attached device that did anything, how many URBs each
// endpoint answered in the last period. This is the board's own view of the
// transfer rate, independent of what the PC's input layer filters out.
static void stats_task(void *arg)
{
    uint32_t stall_periods = 0;
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(STATS_PERIOD_S * 1000));
        bool any_stalled = false;
        const char *stalled_busid = NULL;
        xSemaphoreTake(s_sessions_lock, portMAX_DELAY);
        for (int i = 0; i < USBH_MAX_DEVICES; i++) {
            session_t *s = s_sessions[i];
            if (s == NULL) {
                continue;
            }
            char line[200];
            int n = 0;
            for (int k = 0; k < s->num_eps && n < (int)sizeof(line) - 48; k++) {
                endpoint_t *ep = &s->ep[k];
                uint32_t ok = ep->n_ok - ep->logged_ok;
                uint32_t failed = ep->n_failed - ep->logged_failed;
                ep->logged_ok += ok;
                ep->logged_failed += failed;
                if (ok || failed) {
                    n += snprintf(line + n, sizeof(line) - n, "  ep%02x %u ok", ep->addr, (unsigned)ok);
                    if (failed) {
                        n += snprintf(line + n, sizeof(line) - n, " %u failed", (unsigned)failed);
                    }
                }
            }
            uint32_t unlinked = s->n_unlinked - s->logged_unlinked;
            s->logged_unlinked += unlinked;
            if (unlinked) {
                n += snprintf(line + n, sizeof(line) - n, "  %u unlinked", (unsigned)unlinked);
            }
            if (n) {
                ESP_LOGI(TAG, "%s last %d s:%s", s->dev.busid, STATS_PERIOD_S, line);
            } else if (s->in_flight > 0) {
                any_stalled = true;
                stalled_busid = s->dev.busid;
                ESP_LOGE(TAG, "%s STALLED (%ds): in_flight=%d", s->dev.busid, STATS_PERIOD_S, s->in_flight);
                for (int k = 0; k < s->num_eps; k++) {
                    endpoint_t *ep = &s->ep[k];
                    if (ep->active) {
                        ESP_LOGE(TAG, "  ep%02x active seq=%u in=%d len=%u done=%u unlinked=%d",
                                 ep->addr, (unsigned)ep->active->seqnum, (int)ep->active->in,
                                 (unsigned)ep->active->length, (unsigned)ep->active->done,
                                 (int)ep->active->unlinked);
                    }
                }
            }
        }
        xSemaphoreGive(s_sessions_lock);

        if (any_stalled) {
            if (stall_periods == 0 || (stall_periods % 6) == 0) {
                usbh_dump_debug(stalled_busid);
            }
            stall_periods++;
        } else {
            stall_periods = 0;
        }
    }
}

// ------------------------------------------------------------------ sessions

// Called on the USB client task when the device is unplugged.
static void session_device_gone(void *arg)
{
    session_kill(arg);
}

static bool session_open_endpoints(session_t *s)
{
    s->num_eps = 1 + s->dev.num_endpoints;
    for (int i = 0; i < s->num_eps; i++) {
        endpoint_t *ep = &s->ep[i];
        size_t size;
        ep->sess = s;
        if (i == 0) {
            ep->addr = 0;
            ep->type = USB_TRANSFER_TYPE_CTRL;
            ep->mps = s->dev.desc.bMaxPacketSize0;
            size = 8 + round_up(CTRL_MAX_DATA, ep->mps);
        } else {
            const usbh_endpoint_t *src = &s->dev.ep[i - 1];
            ep->addr = src->addr;
            ep->type = src->type;
            ep->mps = src->mps ? src->mps : 8;
            ep->chunk = ep->mps * (ep->type == USB_TRANSFER_TYPE_INTR ? INTR_CHUNK_PACKETS
                                   : CHUNK_MAX_PACKETS);
            size = ep->chunk;
        }
        if (usb_host_transfer_alloc(size, 0, &ep->xfer) != ESP_OK) {
            return false;
        }
        ep->xfer->device_handle = s->dev.hdl;
        ep->xfer->bEndpointAddress = ep->addr;
        ep->xfer->callback = xfer_cb;
        ep->xfer->context = ep;
    }
    return true;
}

static void session_close(session_t *s)
{
    sessions_set(s, NULL);

    // Stop everything in flight and drop whatever is still queued.
    xSemaphoreTake(s->lock, portMAX_DELAY);
    s->dead = true;
    for (int i = 0; i < s->num_eps; i++) {
        endpoint_t *ep = &s->ep[i];
        while (ep->head) {
            urb_t *next = ep->head->next;
            free(ep->head);
            ep->head = next;
        }
        ep->tail = NULL;
        if (ep->active) {
            if (ep->addr == 0) {
                usbh_cancel_ep0(s->dev.hdl);
            } else {
                usb_host_endpoint_halt(s->dev.hdl, ep->addr);
                usb_host_endpoint_flush(s->dev.hdl, ep->addr);
            }
        }
    }
    xSemaphoreGive(s->lock);

    for (int i = 0; i < 300 && s->in_flight > 0; i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    close(s->sock);
    if (s->in_flight > 0) {
        // The stack still owns a transfer that failed to cancel. Freeing
        // anything now would be a use-after-free, so the device stays reserved
        // until the board is reset.
        ESP_LOGE(TAG, "%s: %d transfer(s) never finished; device stays reserved",
                 s->dev.busid, s->in_flight);
        return;
    }

    for (int i = 0; i < s->num_eps; i++) {
        usb_host_transfer_free(s->ep[i].xfer);
    }
    usbh_unexport(&s->dev);
    ESP_LOGI(TAG, "%s: detached", s->dev.busid);
    vSemaphoreDelete(s->lock);
    vSemaphoreDelete(s->tx_lock);
    free(s);
}

static void session_task(void *arg)
{
    session_t *s = arg;
    wire_hdr_t h;
    while (!s->dead && recv_all(s->sock, &h, sizeof(h))) {
        uint32_t command = ntohl(h.command);
        if (command == CMD_SUBMIT) {
            if (!handle_submit(s, &h)) {
                break;
            }
        } else if (command == CMD_UNLINK) {
            handle_unlink(s, &h);
        } else {
            ESP_LOGE(TAG, "unknown command %u", (unsigned)command);
            break;
        }
    }
    session_close(s);
    vTaskDelete(NULL);
}

// Handles OP_REQ_IMPORT. Returns true if the socket now belongs to a session.
static bool start_session(int sock, const char *busid)
{
    op_header_t op = { htons(USBIP_VERSION), htons(OP_REP_IMPORT), htonl(1) };
    session_t *s = calloc(1, sizeof(session_t));
    if (s == NULL) {
        send_all(sock, &op, sizeof(op));
        return false;
    }
    s->sock = sock;

    esp_err_t err = usbh_export(busid, session_device_gone, s, &s->dev);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "import of %s refused: %s", busid, esp_err_to_name(err));
        send_all(sock, &op, sizeof(op));
        free(s);
        return false;
    }

    s->lock = xSemaphoreCreateMutex();
    s->tx_lock = xSemaphoreCreateMutex();
    if (!s->lock || !s->tx_lock || !session_open_endpoints(s)) {
        ESP_LOGE(TAG, "%s: out of memory", busid);
        for (int i = 0; i < s->num_eps; i++) {
            usb_host_transfer_free(s->ep[i].xfer);
        }
        usbh_unexport(&s->dev);
        send_all(sock, &op, sizeof(op));
        free(s);
        return false;
    }

    uint8_t reply[sizeof(op_header_t) + sizeof(wire_device_t)];
    op.status = 0;
    memcpy(reply, &op, sizeof(op));
    fill_wire_device((wire_device_t *)(reply + sizeof(op)), &s->dev);
    send_all(sock, reply, sizeof(reply));

    // From here on the client only talks URBs; waiting for one can take forever.
    struct timeval forever = { 0 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &forever, sizeof(forever));

    ESP_LOGI(TAG, "%s: attached", busid);
    sessions_set(NULL, s);
    if (xTaskCreatePinnedToCore(session_task, "usbip_dev", 4096, s, SESSION_TASK_PRIO,
                                NULL, SESSION_CORE) != pdPASS) {
        session_close(s);
    }
    return true;
}

static void handle_connection(int sock)
{
    int one = 1;
    setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    setsockopt(sock, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
    struct timeval timeout = { .tv_sec = 3 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));

    op_header_t op;
    if (!recv_all(sock, &op, sizeof(op))) {
        close(sock);
        return;
    }
    uint16_t code = ntohs(op.code);
    if (code == OP_REQ_DEVLIST) {
        reply_devlist(sock);
    } else if (code == OP_REQ_IMPORT) {
        char busid[33] = { 0 };
        if (recv_all(sock, busid, 32) && start_session(sock, busid)) {
            return;
        }
    } else {
        ESP_LOGW(TAG, "unknown request 0x%04x", code);
    }
    close(sock);
}

static void listen_task(void *arg)
{
    int ls = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(USBIP_PORT),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (ls < 0 || bind(ls, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(ls, 4) != 0) {
        ESP_LOGE(TAG, "cannot listen on port %d", USBIP_PORT);
        vTaskDelete(NULL);
    }
    ESP_LOGI(TAG, "listening on port %d", USBIP_PORT);
    while (1) {
        int sock = accept(ls, NULL, NULL);
        if (sock >= 0) {
            handle_connection(sock);
        }
    }
}

void usbip_start(void)
{
    s_sessions_lock = xSemaphoreCreateMutex();
    xTaskCreatePinnedToCore(stats_task, "usbip_stats", 3072, NULL, 1, NULL, SESSION_CORE);
    xTaskCreatePinnedToCore(listen_task, "usbip_listen", 4096, NULL, LISTEN_TASK_PRIO,
                            NULL, SESSION_CORE);
}
