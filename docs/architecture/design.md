# Design

The decisions behind the firmware and the rules that must keep holding. The limits of the USB host stack that forced some of them are in [usb-host-limits.md](usb-host-limits.md).

## Goal

Make the USB devices behind a hub appear on a PC as if plugged into it, over the network. The devices are a sim racing wheelbase and pedals: a few hundred bytes a millisecond at most. **Latency comes first; bandwidth barely matters.**

## Decisions

- **Standard USB/IP, no custom client.** The board speaks USB/IP v1.1.1 on TCP port 3240. Linux attaches with the stock `usbip` tool and `vhci-hcd`; Windows uses usbip-win2. The wire format is therefore a contract with clients we do not control and must not be changed.
- **One TCP connection per exported device.** USB/IP works this way anyway. It means devices never queue behind each other: a slow transfer on one does not delay another.
- **The board owns the hub and exports each device behind it.** The hub itself is not exported.
- **Network and lwIP on core 0, everything USB on core 1.** Core 0 runs the W5500 RX task (`ETH_MAC_FLAG_PIN_TO_CORE`, priority 19), the Wi-Fi driver task (`CONFIG_ESP_WIFI_TASK_PINNED_TO_CORE_0=y`, priority 23, when selected), and lwIP (`CONFIG_LWIP_TCPIP_TASK_AFFINITY_CPU0=y`). The USB host task (21), the USB client task (20), the per-session TX (19) and RX (18) tasks, and the listener (5) are pinned to core 1, so network work does not delay a transfer callback and completed USB transfers preempt socket work immediately.
- **The transport is replaceable.** The USB/IP server only uses lwIP sockets. Compile-time Kconfig (`CONFIG_IPUSB_NET_ETH` / `CONFIG_IPUSB_NET_WIFI`) switches between W5500 SPI Ethernet and Wi-Fi inside `main/net.c` without touching the server.

## Latency rules

Each of these was chosen to remove a wait. Keep them when changing the code.

- W5500 Ethernet runs on SPI2's native IOMUX pins at 40 MHz in half-duplex mode (`SPI_DMA_DISABLED`), holds SPI2 permanently (`spi_device_acquire_bus`), drives `GPSPI2`'s 64-byte hardware FIFO directly from `IRAM_ATTR` read/write helpers (~1.2 µs per register access instead of ~22 µs through `spi_device_polling_transmit` + GDMA), uses `ESP_INTR_FLAG_IRAM` on the active-low `INT` GPIO ISR, and overrides `espressif/wiznet_common`'s `INTLEVEL` (`0xFFFF` / ~1.75 ms hold-off) to `0x0040` (~1.7 µs).
- Firmware builds with `-O2` (`CONFIG_COMPILER_OPTIMIZATION_PERF=y`), 80 MHz QIO flash, 80 MHz octal PSRAM, 32 KB instruction cache / 64 KB data cache, lwIP core locking + direct input (`CONFIG_LWIP_TCPIP_CORE_LOCKING=y`, `CONFIG_LWIP_TCPIP_CORE_LOCKING_INPUT=y`), 64 KB TCP send/receive windows with SACK and a 50 ms fast timer, and IRAM placement for FreeRTOS (`CONFIG_FREERTOS_IN_IRAM=y`), lwIP, Wi-Fi, SPI, and GPIO hot paths.
- Wi-Fi power save is disabled before and after radio start (`WIFI_PS_NONE`), Wi-Fi config stays in RAM (`WIFI_STORAGE_RAM`) so runtime setup never stalls tasks on NVS flash writes, 2.4 GHz 802.11n HT40 maximum bandwidth negotiation is enabled (`WIFI_BW40`, `max_bandwidth_negotiation_enabled_2g`), TX power adapts to close-range RSSI (`7 dBm` above `-28 dBm`, `11 dBm` above `-36 dBm`, `15 dBm` above `-45 dBm`, `20 dBm` otherwise) to prevent 2.4 GHz front-end LNA saturation on 64-QAM (`MCS7`), internal-SRAM Wi-Fi DMA buffers are pre-allocated statically (`25` static RX, `24` static TX, `64` dynamic RX) for zero per-packet heap allocations, and 802.11n A-MPDU TX/RX is disabled (`AMPDU_TX_ENABLED=n`, `AMPDU_RX_ENABLED=n`) to eliminate ~4.3 ms TX aggregation holds and Block-Ack reorder stalls on sub-100 B 1 kHz HID frames.
- `TCP_NODELAY` and `IP_TOS = 0xe0` (CS7 / IP Precedence 7, mapping to 802.11 WMM `AC_VO` for `CWmin=3, CWmax=7, AIFSN=2` minimum contention backoff with immediate 802.11 ACK) on every session socket. Single replies leave directly from `urb->buf` in one `send()` with zero extra copy; when multiple small replies are already queued, `usbip_tx` packs up to one TCP MSS (`1440` B) into one `send()`, and `usbip_dev` drains all complete commands already in its 512-byte user-space RX buffer before waking `usbip_tx` so coalesced OUT transfers (such as force feedback) submit to USB immediately.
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
- If a USB packet completes before the client's next `CMD_SUBMIT` arrives over the network, it is stored in a lossless internal-SRAM FIFO staging ring (`in_flight <= 2`, `in_flight + staged <= 3`). Keeping prefetch depth at 3 keeps both HCD hardware buffers armed even while 1 packet sits staged across 1–3 ms Wi-Fi RTTs without building standing bufferbloat. When `CMD_SUBMIT` arrives, it is answered immediately (`0 µs` USB wait) unless another reply on the same Interrupt IN endpoint just left `< 750 µs` earlier (with no deeper multi-URB queue), in which case a one-shot timer spaces the twin reply to `1.00 ms` so Windows `hidclass`'s two ping-pong IRPs stay anti-phased (~1 ms apart) instead of locking into `0.02 ms` clumps after a Wi-Fi burst.
- If the client stops polling (closes the input device), at most 3 packets fill the staging ring and USB polling stops automatically with zero dropped or overwritten packets; `CMD_UNLINK` and `ClearFeature(ENDPOINT_HALT)` clear and flush the pipeline cleanly.
- Because the USB frame wait now runs in parallel with the network round trip ($T_{\text{cycle}} = \max(T_{\text{USB interval}}, T_{\text{RTT}}/K)$), the 1 ms wheelbase runs at **`1.00 ms` median / `1.27 ms` 99%** (~980–998 reports/s) over W5500 Ethernet and **`1.01 ms` median / `1.32 ms` 75% / `3.10 ms` 90%** (~640–655 reports/s with Windows `K=2`, ~920/s at `K=8`) over 2.4 GHz Wi-Fi. See [../logs/latency.md](../logs/latency.md).

## Not supported

- Isochronous transfers (audio, webcams).
- Alternate interface settings other than 0, and devices that need a second configuration.
- High-speed devices: the controller is full speed only.
- A hub behind the hub.
