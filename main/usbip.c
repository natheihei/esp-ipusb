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
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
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

// Interrupt IN endpoints use two single-packet transfers matching HCD's
// hardware double-buffering (NUM_BUFFERS = 2), a 3-deep lossless internal-SRAM
// staging ring, and 1 ms anti-phase reply pacing so Windows hidclass's
// 2 ping-pong IRPs stay spaced ~1 ms apart instead of clumping into 0.02 ms pairs.
#define INTR_XFER_SLOTS         2
#define INTR_STAGE_SLOTS        4
#define INTR_PREFETCH_DEPTH     3
#define INTR_PACE_STEADY_MIN_US 750
#define INTR_PACE_STEADY_TGT_US 1000
#define INTR_PACE_CATCH_MIN_US  500
#define INTR_PACE_CATCH_TGT_US  600

// Pre-allocated internal-SRAM pool for small URBs (HID IN/OUT, control, unlink)
// to avoid per-transfer heap lock contention at 1 kHz+.
#define URB_POOL_DATA       128
#define URB_POOL_COUNT      16

// Buffered socket reader and zero-delay reply batcher sizes for coalesced packets.
#define SOCK_RX_BUF         512
#define TX_BATCH_BUF        1440

// IP Precedence 7 (CS7 / UP 7) maps to 802.11 WMM AC_VO (CWmin=3, CWmax=7,
// AIFSN=2: minimum contention backoff with immediate non-AMPDU ACK) and
// highest DiffServ priority on wired switches.
#define USBIP_IP_TOS        0xe0

// Maximum number of distinct (interface, type, report ID) entries tracked per
// imported HID device so over-length GET_REPORT requests can be clamped to the
// report's actual wire length (working around devices such as STM32 CustomHID
// firmwares that omit a trailing ZLP when a report is an exact multiple of MPS).
#define HID_MAX_REPORTS     32

// How often each attached device's transfer counts are logged.
#define STATS_PERIOD_S      5

#define SESSION_CORE        1
#define TX_TASK_PRIO        19
#define SESSION_TASK_PRIO   18
#define LISTEN_TASK_PRIO    5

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
    bool unlinked;          // answer with RET_UNLINK (using `status`)
    uint8_t clear_halt_ep;  // set on ClearFeature(ENDPOINT_HALT): endpoint to resync afterwards
    uint8_t setup[8];
    uint8_t buf[];          // reply header, then data
} urb_t;

#define URB_SLOT_SIZE   ((sizeof(urb_t) + HDR + URB_POOL_DATA + 3) & ~(size_t)3)

typedef struct {
    int status;
    uint16_t len;
    uint8_t *data;
} staged_pkt_t;

typedef struct {
    int sock;
    size_t pos, len;
    uint8_t buf[SOCK_RX_BUF];
} sock_rx_t;

typedef struct {
    uint8_t intf;
    uint8_t type;           // 1 = Input, 2 = Output, 3 = Feature
    uint8_t id;
    uint16_t bytes;
} hid_report_len_t;

struct session;

// One endpoint of the imported device.
// Non-interrupt-IN endpoints keep one URB in flight so multi-chunk URBs never
// interleave. Interrupt IN endpoints double-buffer two 1-packet transfers into
// a 3-packet lossless staging ring so every 1 ms USB SOF is serviced on time.
typedef struct {
    struct session *sess;
    uint8_t addr;           // 0 = control endpoint
    uint8_t type;
    uint16_t mps;
    uint32_t chunk;         // most bytes moved by one transfer
    usb_transfer_t *xfer[INTR_XFER_SLOTS];
    bool xfer_busy[INTR_XFER_SLOTS];
    uint8_t num_xfers;
    uint8_t next_submit_slot;
    bool prefetch_armed;
    bool canceling;
    uint8_t staged_head;
    uint8_t staged_count;
    staged_pkt_t staged[INTR_STAGE_SLOTS];
    int64_t last_reply_us;
    esp_timer_handle_t pace_timer;
    urb_t *active;
    urb_t *head, *tail;
    uint32_t n_ok, n_failed;            // URBs answered, for the periodic log
    uint32_t logged_ok, logged_failed;
} endpoint_t;

typedef struct session {
    int sock;
    usbh_device_t dev;
    SemaphoreHandle_t lock;     // endpoints and in_flight
    TaskHandle_t tx_task;
    SemaphoreHandle_t tx_done;
    portMUX_TYPE tx_q_lock;
    urb_t *tx_head, *tx_tail;
    volatile bool tx_notify_deferred;
    volatile bool pace_due;
    volatile bool tx_stop;
    uint8_t tx_batch[TX_BATCH_BUF] __attribute__((aligned(4)));
    portMUX_TYPE pool_lock;
    uint32_t pool_free_mask;
    uint8_t pool_mem[URB_POOL_COUNT][URB_SLOT_SIZE] __attribute__((aligned(4)));
    endpoint_t ep[1 + USBH_MAX_ENDPOINTS];
    int num_eps;
    hid_report_len_t hid_reports[HID_MAX_REPORTS];
    int num_hid_reports;
    int in_flight;              // transfers handed to the USB stack
    uint32_t n_unlinked, logged_unlinked;
    volatile bool dead;
} session_t;

static session_t *s_sessions[USBH_MAX_DEVICES];
static SemaphoreHandle_t s_sessions_lock;

static const char *TAG = "usbip";

static inline bool ep_is_intr_in(const endpoint_t *ep)
{
    return ep->addr != 0 && ep->type == USB_TRANSFER_TYPE_INTR && (ep->addr & 0x80) != 0;
}

static inline bool ep_any_xfer_busy(const endpoint_t *ep)
{
    for (int i = 0; i < ep->num_xfers; i++) {
        if (ep->xfer_busy[i]) {
            return true;
        }
    }
    return false;
}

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

static inline void session_flush_tx(session_t *s);

static bool rx_read(session_t *s, sock_rx_t *rx, void *dst, size_t need)
{
    uint8_t *p = dst;
    while (need > 0) {
        if (rx->pos < rx->len) {
            size_t avail = rx->len - rx->pos;
            size_t copy = MIN(avail, need);
            memcpy(p, rx->buf + rx->pos, copy);
            rx->pos += copy;
            p += copy;
            need -= copy;
            continue;
        }
        // Flush any replies queued while draining the buffered packet before
        // entering lwIP or blocking in recv().
        session_flush_tx(s);
        if (need >= sizeof(rx->buf)) {
            return recv_all(rx->sock, p, need);
        }
        int n = recv(rx->sock, rx->buf, sizeof(rx->buf), 0);
        if (n <= 0) {
            return false;
        }
        rx->pos = 0;
        rx->len = (size_t)n;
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

// Parses a USB HID Report Descriptor to record the exact wire byte length of
// each (interface, report_type, report_id). Call with s->lock held.
static void hid_parse_report_desc(session_t *s, uint8_t intf, const uint8_t *desc, uint32_t len)
{
    int dst = 0;
    for (int i = 0; i < s->num_hid_reports; i++) {
        if (s->hid_reports[i].intf != intf) {
            s->hid_reports[dst++] = s->hid_reports[i];
        }
    }
    s->num_hid_reports = dst;

    struct {
        uint8_t type;
        uint8_t id;
        uint32_t bits;
    } acc[HID_MAX_REPORTS];
    int n_acc = 0;

    struct {
        uint32_t size;
        uint32_t count;
        uint8_t id;
    } stack[8];
    int sp = 0;

    uint32_t report_size = 0;
    uint32_t report_count = 0;
    uint8_t report_id = 0;
    bool uses_id = false;

    uint32_t i = 0;
    while (i < len) {
        uint8_t b = desc[i];
        if (b == 0xfe) {
            if (i + 2 > len) {
                break;
            }
            uint32_t dlen = desc[i + 1];
            if (i + 3 + dlen > len) {
                break;
            }
            i += 3 + dlen;
            continue;
        }
        uint32_t sz_code = b & 0x03;
        uint32_t dlen = (sz_code == 3) ? 4 : sz_code;
        if (i + 1 + dlen > len) {
            break;
        }
        uint32_t val = 0;
        for (uint32_t k = 0; k < dlen; k++) {
            val |= (uint32_t)desc[i + 1 + k] << (8 * k);
        }
        i += 1 + dlen;

        switch (b & 0xfc) {
        case 0x74:
            report_size = val;
            break;
        case 0x94:
            report_count = val;
            break;
        case 0x84:
            report_id = (uint8_t)val;
            uses_id = true;
            break;
        case 0xa4:
            if (sp < 8) {
                stack[sp].size = report_size;
                stack[sp].count = report_count;
                stack[sp].id = report_id;
                sp++;
            }
            break;
        case 0xb4:
            if (sp > 0) {
                sp--;
                report_size = stack[sp].size;
                report_count = stack[sp].count;
                report_id = stack[sp].id;
            }
            break;
        case 0x80:
        case 0x90:
        case 0xb0: {
            uint8_t rtype = ((b & 0xfc) == 0x80) ? 1 : (((b & 0xfc) == 0x90) ? 2 : 3);
            int idx = -1;
            for (int k = 0; k < n_acc; k++) {
                if (acc[k].type == rtype && acc[k].id == report_id) {
                    idx = k;
                    break;
                }
            }
            if (idx < 0 && n_acc < HID_MAX_REPORTS) {
                idx = n_acc++;
                acc[idx].type = rtype;
                acc[idx].id = report_id;
                acc[idx].bits = 0;
            }
            if (idx >= 0 && report_size <= 4096 && report_count <= 4096) {
                acc[idx].bits += report_size * report_count;
            }
            break;
        }
        default:
            break;
        }
    }

    for (int k = 0; k < n_acc && s->num_hid_reports < HID_MAX_REPORTS; k++) {
        uint32_t bytes = (acc[k].bits + 7) / 8 + (uses_id ? 1 : 0);
        if (bytes > 0 && bytes <= CTRL_MAX_DATA) {
            s->hid_reports[s->num_hid_reports++] = (hid_report_len_t){
                .intf = intf,
                .type = acc[k].type,
                .id = acc[k].id,
                .bytes = (uint16_t)bytes,
            };
        }
    }
}

static uint16_t hid_lookup_report_len(const session_t *s, uint8_t intf, uint8_t type, uint8_t id)
{
    for (int i = 0; i < s->num_hid_reports; i++) {
        if (s->hid_reports[i].intf == intf &&
            s->hid_reports[i].type == type &&
            s->hid_reports[i].id == id) {
            return s->hid_reports[i].bytes;
        }
    }
    return 0;
}

static urb_t *urb_alloc(session_t *s, uint32_t length)
{
    urb_t *urb = NULL;
    if (length <= URB_POOL_DATA) {
        portENTER_CRITICAL(&s->pool_lock);
        uint32_t mask = s->pool_free_mask;
        if (mask) {
            int idx = __builtin_ctz(mask);
            s->pool_free_mask = mask & ~(1u << idx);
            urb = (urb_t *)s->pool_mem[idx];
        }
        portEXIT_CRITICAL(&s->pool_lock);
    }
    if (urb == NULL) {
        urb = malloc(sizeof(urb_t) + HDR + length);
        if (urb == NULL) {
            return NULL;
        }
    }
    memset(urb, 0, sizeof(*urb));
    return urb;
}

static void urb_free(session_t *s, urb_t *urb)
{
    uintptr_t addr = (uintptr_t)urb;
    uintptr_t base = (uintptr_t)s->pool_mem;
    if (addr >= base && addr < base + sizeof(s->pool_mem)) {
        uint32_t idx = (uint32_t)((addr - base) / URB_SLOT_SIZE);
        portENTER_CRITICAL(&s->pool_lock);
        s->pool_free_mask |= (1u << idx);
        portEXIT_CRITICAL(&s->pool_lock);
    } else {
        free(urb);
    }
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

static size_t urb_prepare_wire(urb_t *urb)
{
    wire_hdr_t *h = (wire_hdr_t *)urb->buf;
    size_t len = HDR;
    memset(h, 0, HDR);
    if (urb->unlinked) {
        h->command = htonl(RET_UNLINK);
        h->seqnum = htonl(urb->unlink_seqnum);
        h->ret_unlink.status = htonl(urb->status);
    } else {
        h->command = htonl(RET_SUBMIT);
        h->seqnum = htonl(urb->seqnum);
        h->ret.status = htonl(urb->status);
        h->ret.actual_length = htonl(urb->done);
        if (urb->in) {
            len += urb->done;
        }
    }
    return len;
}

// Queues one or more completed URBs for the per-session TX task so the USB
// client task never blocks inside send() across 1 ms USB SOF boundaries.
// When `notify_now` is false, session_task is still draining bytes already in
// its user-space RX buffer and will wake `tx_task` via session_flush_tx()
// before calling recv(), letting coalesced commands submit to USB first and
// coalesced replies leave in a single TCP segment.
static void session_queue_reply(session_t *s, urb_t *list, bool notify_now)
{
    if (list == NULL) {
        return;
    }
    urb_t *last = list;
    while (last->next) {
        last = last->next;
    }
    bool drop = false;
    portENTER_CRITICAL(&s->tx_q_lock);
    if (s->dead || s->tx_stop) {
        drop = true;
    } else {
        if (s->tx_tail) {
            s->tx_tail->next = list;
        } else {
            s->tx_head = list;
        }
        s->tx_tail = last;
        s->tx_notify_deferred = !notify_now;
    }
    portEXIT_CRITICAL(&s->tx_q_lock);

    if (drop) {
        while (list) {
            urb_t *next = list->next;
            urb_free(s, list);
            list = next;
        }
        return;
    }
    if (notify_now) {
        xTaskNotifyGive(s->tx_task);
    }
}

static void session_enqueue_reply(session_t *s, urb_t *list)
{
    session_queue_reply(s, list, true);
}

static inline void session_flush_tx(session_t *s)
{
    if (!s->tx_notify_deferred) {
        return;
    }
    bool notify = false;
    portENTER_CRITICAL(&s->tx_q_lock);
    if (s->tx_notify_deferred) {
        s->tx_notify_deferred = false;
        notify = (s->tx_head != NULL && !s->dead && !s->tx_stop);
    }
    portEXIT_CRITICAL(&s->tx_q_lock);
    if (notify) {
        xTaskNotifyGive(s->tx_task);
    }
}

static void ep_pump_intr_in(endpoint_t *ep);
static void ep_drain_staged_intr(endpoint_t *ep, int64_t now_us, urb_t ***tail);

static void intr_pace_timer_cb(void *arg)
{
    session_t *s = arg;
    bool notify = false;
    portENTER_CRITICAL(&s->tx_q_lock);
    if (!s->dead && !s->tx_stop) {
        s->pace_due = true;
        notify = true;
    }
    portEXIT_CRITICAL(&s->tx_q_lock);
    if (notify && s->tx_task) {
        xTaskNotifyGive(s->tx_task);
    }
}

static void session_tx_task(void *arg)
{
    session_t *s = arg;
    while (1) {
        bool pace_due = false;
        portENTER_CRITICAL(&s->tx_q_lock);
        if (s->pace_due) {
            s->pace_due = false;
            pace_due = !s->dead && !s->tx_stop;
        }
        portEXIT_CRITICAL(&s->tx_q_lock);

        if (pace_due) {
            urb_t *paced = NULL;
            urb_t **ptail = &paced;
            xSemaphoreTake(s->lock, portMAX_DELAY);
            if (!s->dead) {
                int64_t now_us = esp_timer_get_time();
                for (int i = 1; i < s->num_eps; i++) {
                    endpoint_t *ep = &s->ep[i];
                    if (ep_is_intr_in(ep) && ep->staged_count > 0 && ep->head != NULL) {
                        ep_drain_staged_intr(ep, now_us, &ptail);
                        ep_pump_intr_in(ep);
                    }
                }
            }
            xSemaphoreGive(s->lock);
            if (paced) {
                urb_t *last = paced;
                while (last->next) {
                    last = last->next;
                }
                bool drop = false;
                portENTER_CRITICAL(&s->tx_q_lock);
                if (s->dead || s->tx_stop) {
                    drop = true;
                } else {
                    if (s->tx_tail) {
                        s->tx_tail->next = paced;
                    } else {
                        s->tx_head = paced;
                    }
                    s->tx_tail = last;
                }
                portEXIT_CRITICAL(&s->tx_q_lock);
                if (drop) {
                    while (paced) {
                        urb_t *next = paced->next;
                        urb_free(s, paced);
                        paced = next;
                    }
                }
            }
        }

        portENTER_CRITICAL(&s->tx_q_lock);
        urb_t *list = s->tx_head;
        s->tx_head = s->tx_tail = NULL;
        bool need_pace = s->pace_due && !s->dead && !s->tx_stop;
        bool stop = s->tx_stop;
        portEXIT_CRITICAL(&s->tx_q_lock);

        if (list == NULL) {
            if (need_pace) {
                continue;
            }
            if (stop) {
                break;
            }
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }

        while (list) {
            urb_t *urb = list;
            size_t len = urb_prepare_wire(urb);

            // Single reply or large URB: send directly from urb->buf with zero copy.
            if (urb->next == NULL || len > sizeof(s->tx_batch)) {
                list = urb->next;
                urb->next = NULL;
                if (!s->dead && !send_all(s->sock, urb->buf, len)) {
                    session_kill(s);
                }
                urb_free(s, urb);
                continue;
            }

            // Multiple small replies are ready right now: pack up to one TCP MSS
            // so TCP_NODELAY emits a single segment / 802.11 MPDU with zero wait.
            size_t batch_len = 0;
            while (list) {
                urb = list;
                size_t ulen = (batch_len == 0) ? len : urb_prepare_wire(urb);
                if (batch_len > 0 && batch_len + ulen > sizeof(s->tx_batch)) {
                    break;
                }
                list = urb->next;
                urb->next = NULL;
                if (!s->dead) {
                    memcpy(s->tx_batch + batch_len, urb->buf, ulen);
                    batch_len += ulen;
                }
                urb_free(s, urb);
            }
            if (!s->dead && batch_len > 0 && !send_all(s->sock, s->tx_batch, batch_len)) {
                session_kill(s);
            }
        }
    }
    xSemaphoreGive(s->tx_done);
    vTaskDelete(NULL);
}

// ----------------------------------------------------------------- transfers

// Keeps up to INTR_XFER_SLOTS single-packet Interrupt IN transfers armed in
// HCD's double-buffered DMA slots whenever the endpoint is actively polled.
// Call with s->lock held.
static void ep_pump_intr_in(endpoint_t *ep)
{
    session_t *s = ep->sess;
    if (s->dead || ep->canceling) {
        return;
    }
    int desired = ep->prefetch_armed ? INTR_PREFETCH_DEPTH : (ep->head ? 1 : 0);
    int in_flight_ep = 0;
    for (int i = 0; i < ep->num_xfers; i++) {
        if (ep->xfer_busy[i]) {
            in_flight_ep++;
        }
    }
    int base = ep->next_submit_slot;
    for (int k = 0; k < ep->num_xfers; k++) {
        if (in_flight_ep + ep->staged_count >= desired) {
            break;
        }
        int slot = (base + k) % ep->num_xfers;
        if (ep->xfer_busy[slot]) {
            continue;
        }
        usb_transfer_t *xt = ep->xfer[slot];
        xt->flags = 0;
        xt->num_bytes = ep->mps;
        if (usb_host_transfer_submit(xt) != ESP_OK) {
            ep->prefetch_armed = false;
            break;
        }
        ep->xfer_busy[slot] = true;
        ep->next_submit_slot = (slot + 1) % ep->num_xfers;
        s->in_flight++;
        in_flight_ep++;
    }
}

// Applies one completed Interrupt IN packet (or error) to `urb`.
// Returns true when `urb` is complete and ready to reply.
static bool ep_apply_intr_pkt(const endpoint_t *ep, urb_t *urb, int pkt_status,
                              const uint8_t *pkt_data, uint32_t pkt_len)
{
    if (pkt_status != 0) {
        urb->status = pkt_status;
        return true;
    }
    uint32_t room = urb->length - urb->done;
    uint32_t got = pkt_len;
    if (got > room) {
        urb->status = -LINUX_EOVERFLOW;
        got = room;
    }
    if (got > 0) {
        memcpy(urb->buf + HDR + urb->done, pkt_data, got);
    }
    urb->done += got;
    if (urb->status == 0 && pkt_len == ep->mps && urb->done < urb->length) {
        return false;
    }
    return true;
}

// Drains staged Interrupt IN packets into waiting URBs on ep->head while
// keeping consecutive completions spaced by ~1 ms so Windows hidclass's two
// ping-pong IRPs stay anti-phased instead of locking into 0.02 ms clumps.
// Call with s->lock held.
static void ep_drain_staged_intr(endpoint_t *ep, int64_t now_us, urb_t ***tail)
{
    while (ep->staged_count > 0 && ep->head != NULL) {
        int64_t elapsed = now_us - ep->last_reply_us;
        bool catchup = (ep->head->next != NULL);
        int64_t min_us = catchup ? INTR_PACE_CATCH_MIN_US : INTR_PACE_STEADY_MIN_US;
        int64_t tgt_us = catchup ? INTR_PACE_CATCH_TGT_US : INTR_PACE_STEADY_TGT_US;
        if (elapsed < min_us) {
            if (ep->pace_timer && !esp_timer_is_active(ep->pace_timer)) {
                uint64_t wait_us = (uint64_t)(tgt_us - (elapsed > 0 ? elapsed : 0));
                esp_timer_start_once(ep->pace_timer, wait_us);
            }
            return;
        }
        if (ep->pace_timer && esp_timer_is_active(ep->pace_timer)) {
            esp_timer_stop(ep->pace_timer);
        }
        staged_pkt_t *sp = &ep->staged[ep->staged_head];
        urb_t *front = ep->head;
        bool done = ep_apply_intr_pkt(ep, front, sp->status, sp->data, sp->len);
        ep->staged_head = (ep->staged_head + 1) % INTR_STAGE_SLOTS;
        ep->staged_count--;
        if (done) {
            ep->head = front->next;
            if (ep->head == NULL) {
                ep->tail = NULL;
            }
            front->next = NULL;
            if (front->status == 0) {
                ep->n_ok++;
            } else {
                ep->n_failed++;
                ep->prefetch_armed = false;
            }
            ep->last_reply_us = now_us;
            **tail = front;
            *tail = &front->next;
        }
    }
}

// Submits the next chunk of a non-interrupt-IN endpoint's active URB.
// Call with s->lock held.
static esp_err_t ep_submit(endpoint_t *ep)
{
    session_t *s = ep->sess;
    urb_t *urb = ep->active;
    usb_transfer_t *t = ep->xfer[0];
    const uint8_t *data = urb->buf + HDR;
    esp_err_t err;

    t->flags = 0;
    if (ep->addr == 0) {
        uint16_t wlen = urb->setup[6] | (urb->setup[7] << 8);
        memcpy(t->data_buffer, urb->setup, 8);
        // Windows hidclass often passes the device-wide maximum report buffer
        // length (e.g. 241 B) in HID GET_REPORT even for 64 B report IDs.
        // Clamp wLength to the report's declared HID descriptor length so
        // firmwares that omit a ZLP on exact-MPS reports do not stall EP0.
        if (urb->setup[0] == 0xa1 && urb->setup[1] == 0x01 && urb->setup[5] == 0) {
            uint16_t rlen = hid_lookup_report_len(s, urb->setup[4], urb->setup[3], urb->setup[2]);
            if (rlen > 0 && rlen < wlen) {
                wlen = rlen;
                t->data_buffer[6] = wlen & 0xff;
                t->data_buffer[7] = wlen >> 8;
            }
        }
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
        ep->xfer_busy[0] = true;
        s->in_flight++;
    }
    return err;
}

// Starts queued URBs on a non-interrupt-IN endpoint until one is in flight.
// URBs that cannot start are added to `failed` for the caller to answer.
// Call with s->lock held.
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
        endpoint_t *ep = &s->ep[i];
        if (ep->addr == addr) {
            ep->prefetch_armed = false;
            ep->staged_head = 0;
            ep->staged_count = 0;
            if (ep->pace_timer) {
                esp_timer_stop(ep->pace_timer);
            }
            if (ep_any_xfer_busy(ep)) {
                ep->canceling = true;
            }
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

    if (ep_is_intr_in(ep)) {
        int slot = (ep->num_xfers > 1 && t == ep->xfer[1]) ? 1 : 0;
        ep->xfer_busy[slot] = false;
        s->in_flight--;

        if (ep->canceling || t->status == USB_TRANSFER_STATUS_CANCELED) {
            if (!ep_any_xfer_busy(ep)) {
                ep->canceling = false;
                if (!s->dead) {
                    usb_host_endpoint_clear(s->dev.hdl, ep->addr);
                }
                ep_pump_intr_in(ep);
            }
            xSemaphoreGive(s->lock);
            return;
        }

        int status = 0;
        uint32_t got = 0;
        switch (t->status) {
        case USB_TRANSFER_STATUS_COMPLETED:
            got = MIN(t->actual_num_bytes, ep->mps);
            break;
        case USB_TRANSFER_STATUS_STALL:
            status = -LINUX_EPIPE;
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
        if (status != 0) {
            ep->prefetch_armed = false;
        }

        if (!s->dead && !ep->canceling && ep->staged_count < INTR_STAGE_SLOTS) {
            uint8_t idx = (ep->staged_head + ep->staged_count) % INTR_STAGE_SLOTS;
            staged_pkt_t *sp = &ep->staged[idx];
            sp->status = status;
            sp->len = (uint16_t)got;
            if (got > 0) {
                memcpy(sp->data, t->data_buffer, got);
            }
            ep->staged_count++;
        }
        if (!s->dead && !ep->canceling) {
            ep_drain_staged_intr(ep, esp_timer_get_time(), &tail);
        }

        ep_pump_intr_in(ep);
        xSemaphoreGive(s->lock);
        session_enqueue_reply(s, finished);
        return;
    }

    ep->xfer_busy[0] = false;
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
                if (urb->setup[0] == 0x81 && urb->setup[1] == USB_B_REQUEST_GET_DESCRIPTOR &&
                    urb->setup[3] == 0x22 && urb->setup[5] == 0 && got > 0) {
                    hid_parse_report_desc(s, urb->setup[4], data, got);
                }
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
        ep->canceling = false;
        if (!s->dead) {
            usb_host_endpoint_clear(s->dev.hdl, ep->addr);
        }
    }

    if (more && !urb->unlinked && !s->dead) {
        if (ep_submit(ep) == ESP_OK) {
            xSemaphoreGive(s->lock);
            return;
        }
        status = -LINUX_EPIPE;
    }

    if (urb->unlinked) {
        status = -LINUX_ECONNRESET;
    } else if (status == 0) {
        ep->n_ok++;
    } else {
        ep->n_failed++;
    }
    urb->status = status;
    urb->next = NULL;
    *tail = urb;
    tail = &urb->next;
    ep->active = NULL;
    ep_start_next(ep, &tail);
    xSemaphoreGive(s->lock);

    session_enqueue_reply(s, finished);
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
static bool intercept_control(session_t *s, urb_t *urb, bool notify_now)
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
    session_queue_reply(s, urb, notify_now);
    return true;
}

// Returns false if the connection must be dropped.
static bool handle_submit(session_t *s, sock_rx_t *rx, const wire_hdr_t *h)
{
    uint32_t length = ntohl(h->submit.transfer_buffer_length);
    bool in = ntohl(h->direction) == DIR_IN;
    int32_t packets = ntohl(h->submit.number_of_packets);
    if (length > URB_MAX_DATA || (packets != 0 && packets != -1)) {
        ESP_LOGE(TAG, "unsupported URB (length %u, %d isochronous packets)",
                 (unsigned)length, (int)packets);
        return false;
    }

    urb_t *urb = urb_alloc(s, length);
    if (urb == NULL) {
        ESP_LOGE(TAG, "out of memory for a %u byte URB", (unsigned)length);
        return false;
    }
    urb->seqnum = ntohl(h->seqnum);
    urb->flags = ntohl(h->submit.transfer_flags);
    urb->length = length;
    urb->in = in;
    memcpy(urb->setup, h->submit.setup, 8);
    if (!in && length && !rx_read(s, rx, urb->buf + HDR, length)) {
        urb_free(s, urb);
        return false;
    }
    bool notify_now = (rx->pos >= rx->len);

    endpoint_t *ep = find_endpoint(s, ntohl(h->ep), in);
    if (ep == NULL) {
        urb->status = -LINUX_EPIPE;
        session_queue_reply(s, urb, notify_now);
        return true;
    }
    if (ep->addr == 0 && intercept_control(s, urb, notify_now)) {
        return true;
    }

    if (ep_is_intr_in(ep)) {
        urb_t *done_list = NULL;
        urb_t **done_tail = &done_list;

        xSemaphoreTake(s->lock, portMAX_DELAY);
        ep->prefetch_armed = true;
        if (ep->tail) {
            ep->tail->next = urb;
            ep->tail = urb;
        } else {
            ep->head = ep->tail = urb;
        }
        ep_drain_staged_intr(ep, esp_timer_get_time(), &done_tail);
        ep_pump_intr_in(ep);
        xSemaphoreGive(s->lock);

        session_enqueue_reply(s, done_list);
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
        session_queue_reply(s, urb, notify_now);
    }
    return true;
}

static void handle_unlink(session_t *s, const wire_hdr_t *h, bool notify_now)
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
            ep->active->status = -LINUX_ECONNRESET;
            s->n_unlinked++;
            if (ep->addr == 0) {
                usbh_cancel_ep0(s->dev.hdl);
            } else {
                ep->canceling = true;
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
            u->next = NULL;
            queued = u;
            if (ep_is_intr_in(ep) && ep->head == NULL) {
                ep->prefetch_armed = false;
                ep->staged_head = 0;
                ep->staged_count = 0;
                if (ep->pace_timer) {
                    esp_timer_stop(ep->pace_timer);
                }
                if (!ep->canceling && ep_any_xfer_busy(ep)) {
                    ep->canceling = true;
                    usb_host_endpoint_halt(s->dev.hdl, ep->addr);
                    usb_host_endpoint_flush(s->dev.hdl, ep->addr);
                }
            }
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
        queued->status = -LINUX_ECONNRESET;
        session_queue_reply(s, queued, notify_now);
        return;
    }
    // Already answered: tell the client there was nothing left to cancel.
    urb_t *r = urb_alloc(s, 0);
    if (r) {
        r->unlinked = true;
        r->unlink_seqnum = seqnum;
        r->status = 0;
        session_queue_reply(s, r, notify_now);
    }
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
                    } else if (ep_any_xfer_busy(ep)) {
                        ESP_LOGE(TAG, "  ep%02x intr_in busy head=%d staged=%u",
                                 ep->addr, ep->head != NULL, (unsigned)ep->staged_count);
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

static void session_free_endpoints(session_t *s)
{
    for (int i = 0; i < s->num_eps; i++) {
        endpoint_t *ep = &s->ep[i];
        for (int k = 0; k < INTR_XFER_SLOTS; k++) {
            if (ep->xfer[k]) {
                usb_host_transfer_free(ep->xfer[k]);
                ep->xfer[k] = NULL;
            }
        }
        for (int k = 0; k < INTR_STAGE_SLOTS; k++) {
            free(ep->staged[k].data);
            ep->staged[k].data = NULL;
        }
        if (ep->pace_timer) {
            esp_timer_stop(ep->pace_timer);
            esp_timer_delete(ep->pace_timer);
            ep->pace_timer = NULL;
        }
    }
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
            ep->num_xfers = 1;
            size = 8 + round_up(CTRL_MAX_DATA, ep->mps);
        } else {
            const usbh_endpoint_t *src = &s->dev.ep[i - 1];
            ep->addr = src->addr;
            ep->type = src->type;
            ep->mps = src->mps ? src->mps : 8;
            if (ep_is_intr_in(ep)) {
                ep->chunk = ep->mps;
                ep->num_xfers = INTR_XFER_SLOTS;
                size = ep->mps;
                for (int k = 0; k < INTR_STAGE_SLOTS; k++) {
                    ep->staged[k].data = heap_caps_malloc(ep->mps, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
                    if (ep->staged[k].data == NULL) {
                        return false;
                    }
                }
                const esp_timer_create_args_t targs = {
                    .callback = intr_pace_timer_cb,
                    .arg = s,
                    .dispatch_method = ESP_TIMER_TASK,
                    .name = "intr_pace",
                };
                if (esp_timer_create(&targs, &ep->pace_timer) != ESP_OK) {
                    return false;
                }
            } else {
                ep->chunk = ep->mps * (ep->type == USB_TRANSFER_TYPE_INTR ? INTR_CHUNK_PACKETS
                                       : CHUNK_MAX_PACKETS);
                ep->num_xfers = 1;
                size = ep->chunk;
            }
        }
        for (int k = 0; k < ep->num_xfers; k++) {
            if (usb_host_transfer_alloc(size, 0, &ep->xfer[k]) != ESP_OK) {
                return false;
            }
            ep->xfer[k]->device_handle = s->dev.hdl;
            ep->xfer[k]->bEndpointAddress = ep->addr;
            ep->xfer[k]->callback = xfer_cb;
            ep->xfer[k]->context = ep;
        }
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
        ep->prefetch_armed = false;
        ep->staged_head = 0;
        ep->staged_count = 0;
        if (ep->pace_timer) {
            esp_timer_stop(ep->pace_timer);
        }
        while (ep->head) {
            urb_t *next = ep->head->next;
            urb_free(s, ep->head);
            ep->head = next;
        }
        ep->tail = NULL;
        if (ep_any_xfer_busy(ep)) {
            ep->canceling = true;
            if (ep->addr == 0) {
                usbh_cancel_ep0(s->dev.hdl);
            } else {
                usb_host_endpoint_halt(s->dev.hdl, ep->addr);
                usb_host_endpoint_flush(s->dev.hdl, ep->addr);
            }
        }
    }
    xSemaphoreGive(s->lock);

    for (int i = 0; i < 3000 && s->in_flight > 0; i++) {
        vTaskDelay(pdMS_TO_TICKS(1));
    }

    if (s->tx_task) {
        portENTER_CRITICAL(&s->tx_q_lock);
        s->tx_stop = true;
        portEXIT_CRITICAL(&s->tx_q_lock);
        xTaskNotifyGive(s->tx_task);
        xSemaphoreTake(s->tx_done, portMAX_DELAY);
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

    session_free_endpoints(s);
    usbh_unexport(&s->dev);
    ESP_LOGI(TAG, "%s: detached", s->dev.busid);
    vSemaphoreDelete(s->lock);
    vSemaphoreDelete(s->tx_done);
    free(s);
}

static void session_task(void *arg)
{
    session_t *s = arg;
    sock_rx_t rx = { .sock = s->sock };
    wire_hdr_t h;
    while (!s->dead && rx_read(s, &rx, &h, sizeof(h))) {
        uint32_t command = ntohl(h.command);
        if (command == CMD_SUBMIT) {
            if (!handle_submit(s, &rx, &h)) {
                break;
            }
        } else if (command == CMD_UNLINK) {
            handle_unlink(s, &h, rx.pos >= rx.len);
        } else {
            ESP_LOGE(TAG, "unknown command %u", (unsigned)command);
            break;
        }
    }
    session_flush_tx(s);
    session_close(s);
    vTaskDelete(NULL);
}

// Handles OP_REQ_IMPORT. Returns true if the socket now belongs to a session.
static bool start_session(int sock, const char *busid)
{
    op_header_t op = { htons(USBIP_VERSION), htons(OP_REP_IMPORT), htonl(1) };
    session_t *s = heap_caps_calloc(1, sizeof(session_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (s == NULL) {
        send_all(sock, &op, sizeof(op));
        return false;
    }
    s->sock = sock;
    s->tx_q_lock = (portMUX_TYPE)portMUX_INITIALIZER_UNLOCKED;
    s->pool_lock = (portMUX_TYPE)portMUX_INITIALIZER_UNLOCKED;
    s->pool_free_mask = (1u << URB_POOL_COUNT) - 1u;

    esp_err_t err = usbh_export(busid, session_device_gone, s, &s->dev);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "import of %s refused: %s", busid, esp_err_to_name(err));
        send_all(sock, &op, sizeof(op));
        free(s);
        return false;
    }

    s->lock = xSemaphoreCreateMutex();
    s->tx_done = xSemaphoreCreateBinary();
    if (!s->lock || !s->tx_done || !session_open_endpoints(s)) {
        ESP_LOGE(TAG, "%s: out of memory", busid);
        session_free_endpoints(s);
        usbh_unexport(&s->dev);
        if (s->lock) {
            vSemaphoreDelete(s->lock);
        }
        if (s->tx_done) {
            vSemaphoreDelete(s->tx_done);
        }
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

    if (xTaskCreatePinnedToCore(session_tx_task, "usbip_tx", 3072, s, TX_TASK_PRIO,
                                &s->tx_task, SESSION_CORE) != pdPASS) {
        s->tx_task = NULL;
        session_close(s);
        return true;
    }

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
    int one = 1, tos = USBIP_IP_TOS, keep_idle = 5, keep_intvl = 1, keep_cnt = 3;
    setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    setsockopt(sock, IPPROTO_IP, IP_TOS, &tos, sizeof(tos));
    setsockopt(sock, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
    setsockopt(sock, IPPROTO_TCP, TCP_KEEPIDLE, &keep_idle, sizeof(keep_idle));
    setsockopt(sock, IPPROTO_TCP, TCP_KEEPINTVL, &keep_intvl, sizeof(keep_intvl));
    setsockopt(sock, IPPROTO_TCP, TCP_KEEPCNT, &keep_cnt, sizeof(keep_cnt));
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
