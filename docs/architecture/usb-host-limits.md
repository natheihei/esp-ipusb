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

## EP0 transfers cannot be cancelled through the public API

`usb_host_endpoint_halt`, `flush`, and `clear` reject endpoint 0 (`check_ep_addr` in `usbh.c` requires `addr >= 1`), even though `usbh.c` halts, flushes, and clears `default_pipe` internally via `hcd_pipe_command`.

On Windows, HID clients (such as SimPro Manager calling `HidD_GetFeature`) request a feature report using the device's maximum feature report length (241 bytes on the Simagic Alpha Mini) even when a specific report is 64 bytes (one full-speed packet, no ZLP). The device NAKs forever, Windows times out after 5 s and sends `CMD_UNLINK`, and the client retries with the exact 64-byte length. Without EP0 cancellation the hung transfer blocks EP0 permanently and leaks the exported device on detach.

`main/usbh.c` wraps `hcd_pipe_alloc` and `hcd_pipe_free` (via `-Wl,--wrap`) to record each device's default pipe (`pipe_config->ep_desc == NULL`, `pipe_config->context == dev_hdl`) and exposes `usbh_cancel_ep0()`, which runs `HCD_PIPE_CMD_HALT`, `FLUSH`, and `CLEAR` on that pipe. In addition, `main/usbip.c` parses HID Report Descriptors read on `EP0` and clamps over-length `HID GET_REPORT` `wLength` values to each report's declared length so exact-`bMaxPacketSize0` reports complete immediately without incurring the 5 s timeout.

## Channel activation or disable across a frame boundary can stall DWC2

On ESP32-S3 with `espressif/usb` 1.6.x in Scatter/Gather DMA mode (`espressif/esp-usb#627`), enabling a host channel (`HCCHAR.ChEna = 1` in `usb_dwc_hal_chan_activate`) near a 1 ms full-speed frame boundary can wedge the DWC2 Scatter/Gather descriptor-fetch state machine so all active channels freeze simultaneously while `HFNUM` SOFs, `HPRT`, AHB, and TX/RX FIFOs remain healthy.

A live DWC2 register dump during dual-device + `EP0` stress testing proved two critical details beyond the upstream single-channel `INTR` report:

1. **Non-periodic (`CTRL` / `BULK`) channels trigger the same hazard.** Guarding `USB_DWC_XFER_TYPE_INTR` alone still allowed `CH2` (`EP0 CTRL` SETUP stage, `q0 = 0x87000008`) to wedge with `HCDMAB = 0x00000000` (qTD never fetched) and freeze every active channel (`CH1`, `CH2`, `CH4`, `CH5`, `CH6`) at the same instant — consistent with ESP-IDF's own note in `usb_dwc_ll.h` that `HCTSIZ.SCHED_INFO` affects non-periodic channels on ESP32-S3.
2. **The check and `HCCHAR` write must both run in IRAM with a full-packet pre-SOF margin.** Calling a flash-resident `__real_usb_dwc_hal_chan_activate` after checking `HFNUM.FRREM` (or using only a 20 µs pre-SOF margin, shorter than a ~55 µs 64-byte full-speed packet) leaves a gap before `HCCHAR.ChEna = 1`.

`main/usbh.c` replaces `usb_dwc_hal_chan_activate` and `usb_dwc_hal_chan_request_halt` (via `-Wl,--wrap`) completely in `IRAM_ATTR`: for **all** channel types it programs `HCDMA`/`HCTSIZ` first, spins out of `[~83 µs pre-SOF, 25 µs post-SOF]` (`HFNUM.FRREM < HFIR/12` or `> HFIR - HFIR/40`, bounded at 140 µs / 4096 iterations), and immediately sets `HCCHAR.ChEna = 1` (or `ChDis = 1`) in IRAM. Verified with a 10-minute concurrent `EP0` + 60 Hz FFB + dual-`INTR` torture soak (~328,000 channel activations, 43,689 guarded boundary hits, 0 timeouts, 0 stalls).

## Other limits

- **Full speed only** (12 Mbps). Fine for the rig. Thumb drives run at about 0.4 MB/s through the board.
- **127 packets per transfer.** The largest single transfer is `MIN(65535, 127 * max packet size)`, 8128 bytes at full speed. Longer URBs are split into chunks.
- **Cancelling is per endpoint, not per transfer.** `usb_host_endpoint_halt` plus `flush` cancels everything on a non-zero endpoint (and `usbh_cancel_ep0` does the same for EP0), and it must be `clear`ed before it works again. `usb_host_endpoint_reset_data_toggle` exists for halt recovery.
- **No transfer timeouts.** A transfer the device never answers stays in flight until it is cancelled or the device goes away.
- **One configuration per device.**
- **Hubs are invisible to clients.** A client gets new-device events only for the devices behind the hub.
- `CONFIG_USB_HOST_CONTROL_TRANSFER_MAX_SIZE` (default 256) only sizes the stack's own enumeration transfers. Ours are sized in `main/usbip.c`.
