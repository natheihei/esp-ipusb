# Design

The decisions behind the firmware and the rules that must keep holding. The limits of the USB host stack that forced some of them are in [usb-host-limits.md](usb-host-limits.md).

## Goal

Make the USB devices behind a hub appear on a PC as if plugged into it, over the network. The devices are a sim racing wheelbase and pedals: a few hundred bytes a millisecond at most. **Latency comes first; bandwidth barely matters.**

## Decisions

- **Standard USB/IP, no custom client.** The board speaks USB/IP v1.1.1 on TCP port 3240. Linux attaches with the stock `usbip` tool and `vhci-hcd`; Windows uses usbip-win2. The wire format is therefore a contract with clients we do not control and must not be changed.
- **One TCP connection per exported device.** USB/IP works this way anyway. It means devices never queue behind each other: a slow transfer on one does not delay another.
- **The board owns the hub and exports each device behind it.** The hub itself is not exported.
- **Network and lwIP on core 0, everything USB on core 1.** Core 0 runs the W5500 RX task (`ETH_MAC_FLAG_PIN_TO_CORE`, priority 19), Wi-Fi (when selected), and lwIP (`CONFIG_LWIP_TCPIP_TASK_AFFINITY_CPU0=y`). The USB host task (21), the USB client task (20), the per-session TX (19) and RX (18) tasks, and the listener (5) are pinned to core 1, so network work does not delay a transfer callback and completed USB transfers preempt socket work immediately.
- **The transport is replaceable.** The USB/IP server only uses lwIP sockets. Compile-time Kconfig (`CONFIG_IPUSB_NET_ETH` / `CONFIG_IPUSB_NET_WIFI`) switches between W5500 SPI Ethernet and Wi-Fi inside `main/net.c` without touching the server.

## Latency rules

Each of these was chosen to remove a wait. Keep them when changing the code.

- W5500 Ethernet runs on SPI2's native IOMUX pins at 40 MHz in half-duplex mode (`SPI_DMA_DISABLED`), holds SPI2 permanently (`spi_device_acquire_bus`), drives `GPSPI2`'s 64-byte hardware FIFO directly from `IRAM_ATTR` read/write helpers (~1.2 µs per register access instead of ~22 µs through `spi_device_polling_transmit` + GDMA), uses `ESP_INTR_FLAG_IRAM` on the active-low `INT` GPIO ISR, and overrides `espressif/wiznet_common`'s `INTLEVEL` (`0xFFFF` / ~1.75 ms hold-off) to `0x0040` (~1.7 µs).
- Firmware builds with `-O2` (`CONFIG_COMPILER_OPTIMIZATION_PERF=y`), 80 MHz QIO flash, 80 MHz octal PSRAM, 32 KB instruction cache / 64 KB data cache, lwIP core locking + direct input (`CONFIG_LWIP_TCPIP_CORE_LOCKING=y`, `CONFIG_LWIP_TCPIP_CORE_LOCKING_INPUT=y`), and IRAM placement for lwIP, SPI, and GPIO hot paths.
- Wi-Fi power save is off (`WIFI_PS_NONE`). With it on, the radio sleeps between beacons and adds tens of milliseconds.
- `TCP_NODELAY` on every session socket, and each reply goes out as one `send()` of header plus data, so nothing waits for a second segment.
- Transfers are allocated once per endpoint when a device is attached, and each session pre-allocates an internal-SRAM pool of small URB slots (`<= 128` B payload) plus a 512-byte socket RX buffer so 1 kHz HID polling and coalesced OUT transfers do zero heap allocations and a single `recv()`.
- The scheduler tick is 1 ms (`CONFIG_FREERTOS_HZ=1000`).
- Interrupt IN endpoints use lossless double-buffered pre-fetch (see below).

## How a transfer is carried

- **One URB in flight on control, bulk, and interrupt OUT endpoints.** Each such endpoint has one preallocated transfer and a queue of waiting URBs. The controller moves at most 127 packets per transfer, so a longer URB runs as several chunks; keeping a single URB in flight stops chunks of different URBs interleaving on the bus.
- **Replies leave from a dedicated per-session TX task (`usbip_tx`).** The USB transfer callback (`xfer_cb`) on `usb_client` immediately re-arms the USB endpoint and hands completed URBs to a lockless/spinlock FIFO drained by `usbip_tx`. This ensures `usb_client` never blocks inside `send()` across 1 ms USB SOF frame boundaries when two devices complete in the same frame.
- **Some control requests never reach the device, or are clamped to the HID descriptor.** `SET_CONFIGURATION` and `SET_INTERFACE` are answered locally, because the host stack has already configured the device and supports only one configuration and alternate setting 0. `ClearFeature(ENDPOINT_HALT)` is passed on, and then the host-side data toggle is reset to match the device's. When a HID Report Descriptor is read on `ep 0`, `usbip.c` records each `(interface, type, report ID)` byte length and clamps over-length `HID GET_REPORT` `wLength` values (such as Windows `hidclass` requesting `FeatureReportByteLength = 241` B when reading a 64 B Feature Report) so STM32 CustomHID firmwares that omit a trailing ZLP on exact-`bMaxPacketSize0` reports complete immediately instead of stalling `ep 0`.
- **Unlink** of an in-flight transfer halts and flushes its endpoint (including control transfers on EP0 via `usbh_cancel_ep0`).
- **Every 5 s the board logs each attached device's transfer counts** (`usbip: 1-1.2 last 5 s:  ep81 4976 ok  1 unlinked`). This is the board's own view of the rate, unaffected by what the PC's input layer filters out.

## Lossless double-buffered Interrupt IN pre-fetch (updated 2026-12-16)

In pure reactive pass-through, the board waited for each `CMD_SUBMIT` to arrive over Ethernet before arming the USB Interrupt IN endpoint, adding a full 1 ms USB SOF wait in series with the network round trip ($T_{\text{cycle}} = \lceil T_{\text{RTT}}\rceil_{\text{1ms}} + 1\text{ ms}$) and holding the 1 ms wheelbase at 3–4 ms gaps even on 40 MHz W5500 Ethernet.

Unlike a lossy "latest wins" poller (which overwrites unread packets and drops relative mouse deltas or brief button pulses), each Interrupt IN endpoint now uses **2-slot lossless double-buffered pre-fetch**:

- Once a client begins polling an Interrupt IN endpoint, `usbip.c` keeps two single-packet `usb_transfer_t` slots armed in `espressif/usb` (`hcd_dwc`'s native `NUM_BUFFERS = 2` ISR double-buffering), chaining the next 1 ms SOF frame directly inside the USB hardware ISR without waiting for task scheduling.
- If a USB packet completes before the client's next `CMD_SUBMIT` arrives over Ethernet, it is stored in a 2-packet FIFO staging ring (`in_flight + staged <= 2`). When `CMD_SUBMIT` arrives, it is answered immediately (`0 µs` USB wait) and the freed USB slot is re-armed at once.
- If the client stops polling (closes the input device), at most 2 packets fill the staging ring and USB polling stops automatically with zero dropped or overwritten packets; `CMD_UNLINK` and `ClearFeature(ENDPOINT_HALT)` clear and flush the pipeline cleanly.
- Because the USB frame wait now runs in parallel with the Ethernet round trip ($T_{\text{cycle}} = \max(T_{\text{USB interval}}, T_{\text{RTT}}/K)$), the 1 ms wheelbase runs at its native **1.00 ms median / ~1.25–1.60 ms 99%** (~980–998 reports/s). See [../logs/latency.md](../logs/latency.md).

## Not supported

- Isochronous transfers (audio, webcams).
- Alternate interface settings other than 0, and devices that need a second configuration.
- High-speed devices: the controller is full speed only.
- A hub behind the hub.
