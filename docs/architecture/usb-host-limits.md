# Limits of the USB host stack

What the ESP32-S3's USB controller and Espressif's host stack cannot do, and what the firmware does about each. All of it was checked in the source of the `espressif/usb` component, version 1.6.1 (`managed_components/espressif__usb/src/` after a build). **Recheck when that version changes**; `dependencies.lock` pins it.

## 8 host channels, one per open endpoint

`hcd_pipe_alloc` takes a channel when an endpoint is opened and keeps it until the endpoint is closed. With none left it fails with `ESP_ERR_NOT_SUPPORTED` ("No more HCD channels available"). Every device's control endpoint counts, and a hub uses two.

- The rig on a single hub chip needs hub 2 + wheelbase 3 + pedals 2 = **7 of 8**.
- The rig hub's second chip would need 2 more, so it must not be driven as a hub. `enum_filter_cb` in `main/usbh.c` rejects any hub that appears while other devices exist. On a rejection the stack disables that port and removes the device, which frees its channel (`usb_host.c`, `ENUM_EVENT_CANCELED`).
- Turning off `CONFIG_USB_HOST_HUB_MULTI_LEVEL` does **not** do this in 1.6.1. Its check is `if (dev_info.parent.dev_hdl)`, and the parent handle is never set (see below), so the second hub would be initialised anyway.

The board logs the channel total whenever a device comes or goes (`usbh: 2 device(s) present, 5 of 8 channels if all are exported`).

## A failed enumeration leaves the hub port dead

If enumeration fails right after a plug-in (`ENUM: CHECK_ADDR FAILED`, then `EXT_PORT: Port3 disabled while connected, reset attempts=0`), the device stays invisible until it is plugged in again. The stack does not retry: `CONFIG_USB_HOST_EXT_PORT_RESET_ATTEMPTS` exists but is an invisible Kconfig option fixed at 1 ("Todo: IDF-11283").

There is no fix on our side. The workaround is to plug the device in again, and step 5 of `tools/robustness_test.sh` asks for that if it happens. Seen once on the rig, on 2026-12-05.

## Device positions are only known one hub deep

The stack never fills in a device's parent handle (`hub.c`, "TODO: IDF-10023"), only the parent's port number. `bus_path()` in `main/usbh.c` therefore names devices `1-1.<port>` and cannot tell hub levels apart. This is another reason a second hub level is turned away.

## Other limits

- **Full speed only** (12 Mbps). Fine for the rig. Thumb drives run at about 0.4 MB/s through the board.
- **127 packets per transfer.** The largest single transfer is `MIN(65535, 127 * max packet size)`, 8128 bytes at full speed. Longer URBs are split into chunks.
- **Cancelling is per endpoint, not per transfer.** `usb_host_endpoint_halt` plus `flush` cancels everything on an endpoint, and it must be `clear`ed before it works again. `usb_host_endpoint_reset_data_toggle` exists for halt recovery.
- **No transfer timeouts.** A transfer the device never answers stays in flight until it is cancelled or the device goes away.
- **One configuration per device.**
- **Hubs are invisible to clients.** A client gets new-device events only for the devices behind the hub.
- `CONFIG_USB_HOST_CONTROL_TRANSFER_MAX_SIZE` (default 256) only sizes the stack's own enumeration transfers. Ours are sized in `main/usbip.c`.
