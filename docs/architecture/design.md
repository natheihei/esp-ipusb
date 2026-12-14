# Design

The decisions behind the firmware and the rules that must keep holding. The limits of the USB host stack that forced some of them are in [usb-host-limits.md](usb-host-limits.md).

## Goal

Make the USB devices behind a hub appear on a PC as if plugged into it, over the network. The devices are a sim racing wheelbase and pedals: a few hundred bytes a millisecond at most. **Latency comes first; bandwidth barely matters.**

## Decisions

- **Standard USB/IP, no custom client.** The board speaks USB/IP v1.1.1 on TCP port 3240. Linux attaches with the stock `usbip` tool and `vhci-hcd`; Windows will use usbip-win2. The wire format is therefore a contract with clients we do not control and must not be changed.
- **One TCP connection per exported device.** USB/IP works this way anyway. It means devices never queue behind each other: a slow transfer on one does not delay another.
- **The board owns the hub and exports each device behind it.** The hub itself is not exported.
- **Network and lwIP on core 0, everything USB on core 1.** Core 0 runs the W5500 RX task (`ETH_MAC_FLAG_PIN_TO_CORE`), Wi-Fi (when selected), and lwIP (`CONFIG_LWIP_TCPIP_TASK_AFFINITY_CPU0=y`). The USB host task, the USB client task, the listener and the per-device session tasks are pinned to core 1, so network work does not delay a transfer callback.
- **The transport is replaceable.** The USB/IP server only uses lwIP sockets. Compile-time Kconfig (`CONFIG_IPUSB_NET_ETH` / `CONFIG_IPUSB_NET_WIFI`) switches between W5500 SPI Ethernet and Wi-Fi inside `main/net.c` without touching the server.

## Latency rules

Each of these was chosen to remove a wait. Keep them when changing the code.

- W5500 Ethernet runs on SPI2's native IOMUX pins at 40 MHz, holds the SPI2 bus permanently (`spi_device_acquire_bus`, sole device on the bus), uses `SPI_TRANS_USE_TXDATA`/`SPI_TRANS_USE_RXDATA` for `<= 4`-byte register accesses, and overrides `espressif/wiznet_common`'s `INTLEVEL` (`0xFFFF` / ~1.75 ms hold-off) to `0x0180` (~10 µs).
- Firmware is built with `-O2` (`CONFIG_COMPILER_OPTIMIZATION_PERF=y`), which roughly halves ESP-IDF `spi_master` per-call overhead.
- Wi-Fi power save is off (`WIFI_PS_NONE`). With it on, the radio sleeps between beacons and adds tens of milliseconds.
- `TCP_NODELAY` on every session socket, and each reply goes out as one `send()` of header plus data, so nothing waits for a second segment.
- Transfers are allocated once per endpoint when a device is attached, not per request.
- The scheduler tick is 1 ms (`CONFIG_FREERTOS_HZ=1000`).
- Interrupt polls are passed straight through (see below).

## How a transfer is carried

- **One URB in flight per endpoint.** Each endpoint has one preallocated transfer and a queue of waiting URBs. The controller moves at most 127 packets per transfer, so a longer URB runs as several chunks; keeping a single URB in flight stops chunks of different URBs interleaving on the bus.
- **Replies are sent from the USB client task**, straight from the transfer callback. The per-device session task only reads commands. This saves a task switch per reply.
- **Some control requests never reach the device.** `SET_CONFIGURATION` and `SET_INTERFACE` are answered locally, because the host stack has already configured the device and supports only one configuration and alternate setting 0. `ClearFeature(ENDPOINT_HALT)` is passed on, and then the host-side data toggle is reset to match the device's.
- **Unlink** of an in-flight transfer halts and flushes its endpoint. Control transfers cannot be cancelled and are left to finish.
- **Every 5 s the board logs each attached device's transfer counts** (`usbip: 1-1.2 last 5 s:  ep81 560 ok  1 unlinked`). This is the board's own view of the rate, unaffected by what the PC's input layer filters out.

## Pass-through, not "latest wins" (decided 2026-12-05)

The board forwards each interrupt IN request to the device and answers when the device does. The Linux client keeps one request outstanding per endpoint, so the PC receives **one report per network round trip**.

A variant was written in which the board polls HID input endpoints continuously and answers each request with the newest report. It was removed before it was measured. Reasons:

- No firmware change beats one report per round trip, because of the client's one outstanding request. The variant only removes the USB poll wait from each round trip.
- Over Wi-Fi the expected gain was small: from about 7.5 ms between reports to about 5.5 ms.
- On Ethernet the round trip is expected to be 0.5 to 1 ms (an estimate, not measured), at which pass-through should already give the wheelbase a report every 1 to 2 ms and the pedals their native 4 ms.
- It helps input only. Force feedback travels the other way, PC to device, as a single hop with no poll to wait for.
- It loses data on devices that report changes rather than state (a mouse).

Revisit only if Ethernet measurements show the wheelbase stuck at 2 ms and that turns out to matter. The measurements behind this are in [../logs/latency.md](../logs/latency.md).

## Not supported

- Isochronous transfers (audio, webcams).
- Alternate interface settings other than 0, and devices that need a second configuration.
- High-speed devices: the controller is full speed only.
- A hub behind the hub.
