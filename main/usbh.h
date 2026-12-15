#pragma once

#include <stdint.h>

#include "esp_err.h"
#include "usb/usb_host.h"

#define USBH_MAX_DEVICES    8
#define USBH_MAX_INTERFACES 8
#define USBH_MAX_ENDPOINTS  8   // per device, not counting the control endpoint

typedef struct {
    uint8_t addr;       // bEndpointAddress
    uint8_t type;       // usb_transfer_type_t
    uint16_t mps;
    uint8_t interval;
} usbh_endpoint_t;

// What the rest of the firmware knows about one device behind the hub.
typedef struct {
    char busid[16];             // "1-1.2": hub port 2
    uint8_t addr;               // USB address; 0 = no device
    usb_speed_t speed;
    usb_device_handle_t hdl;
    usb_device_desc_t desc;
    uint8_t config_value;
    uint8_t num_interfaces;
    struct {
        uint8_t number, cls, sub, proto;
    } intf[USBH_MAX_INTERFACES];
    uint8_t num_endpoints;
    usbh_endpoint_t ep[USBH_MAX_ENDPOINTS];
} usbh_device_t;

// Called on the USB client task when an exported device is unplugged.
typedef void (*usbh_gone_cb_t)(void *arg);

// Starts the USB host stack on the native USB port and the client task that
// tracks every device behind the hub.
void usbh_start(void);

// The client all transfers are submitted through; their callbacks run on its task.
usb_host_client_handle_t usbh_client(void);

// Copies up to `max` present devices into `out`; returns how many.
int usbh_list(usbh_device_t *out, int max);

// Reserves a device for one network client and opens all its endpoints.
// Fails if it is absent, already exported, or the controller has no channels left.
esp_err_t usbh_export(const char *busid, usbh_gone_cb_t gone_cb, void *arg, usbh_device_t *out);

// Gives a device back. No transfer of its may still be in flight.
void usbh_unexport(const usbh_device_t *dev);

// Cancels any in-flight control transfer on a device's default endpoint (EP0)
// and clears the pipe so subsequent control transfers can proceed.
esp_err_t usbh_cancel_ep0(usb_device_handle_t dev_hdl);

// Dumps DWC2 host controller registers, channel qTDs, and USB task counters.
void usbh_dump_debug(const char *reason);
