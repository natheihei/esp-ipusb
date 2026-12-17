# esp-ipusb

Low-latency USB/IP firmware for **ESP32-S3** (**W5500 Ethernet** or **2.4 GHz Wi-Fi**). Plug a USB hub into the board and its devices appear on a Windows PC over your LAN via [usbip-win2](https://github.com/vadimgrn/usbip-win2) — supporting 1,000 Hz input, DirectInput8 force feedback, and vendor apps like Simagic SimPro Manager.

![esp-ipusb hardware architecture diagram](docs/images/setup-diagram.jpg)

## Latency

Two metrics matter on a force-feedback rig:

- **End-to-end one-way delay** — *time for an event to cross the link and take effect* (PC game FFB → wheel motor, or physical wheel move → PC memory). FFB (`ep01` OUT) cannot be pre-fetched, so each update pays one-way network transit plus the next 1 ms USB frame (`0.5 ms` avg); the motor applies torque immediately without waiting for the return ACK.
- **Inter-report gap** — *spacing between consecutive input reports at the PC* (`1.00 ms` at 1,000 Hz). Lossless pre-fetch on the board keeps reports `~1.0 ms` apart even across a `~2 ms` network round-trip.

### 1. End-to-End One-Way Delay (p50 / p90 / p99)

| Metric | Direct USB | W5500 Ethernet | Tuned Wi-Fi (`DSCP 46`) |
| --- | --- | --- | --- |
| **Force feedback** (`Game → Motor`) | ~0.6 / 1.0 / 1.1 ms | **~1.4 / 1.9 / 2.2 ms** | **~1.6 / 3.0 / ~8 ms** |
| **Input age** (`Wheel → PC Memory`) | ~0.6 / 1.0 / 1.1 ms | **~1.4 / 1.9 / 2.2 ms** | **~2.2 / 4.2 / ~13 ms** |
| **Added closed-loop delay vs. USB** | baseline | **+1.6 ms** *(+2.2 ms p99)* | **+2.6 ms** *(+5.2 ms p90)* |
| **Max synchronous FFB rate** | 1,000 Hz | **~450 Hz** | **~350–380 Hz** |

Ethernet adds **+0.8 ms** one-way with tight p99 bounds. Wi-Fi is nearly as fast 90% of the time (**+1.0 ms** FFB one-way), with ~8–13 ms p99 spikes from shared 2.4 GHz airtime.

### 2. Inter-Report Gap (wheelbase + pedals active)

| Metric | Direct USB | W5500 Ethernet | Tuned Wi-Fi |
| --- | --- | --- | --- |
| **Wheelbase rate** | 1,000 /s | **978 /s** *(998 /s solo)* | **638–654 /s** *(`K=2`; 920 /s at `K=8`)* |
| **Wheelbase gap** (p50 / p90 / p99) | 1.00 / 1.01 / 1.04 ms | **1.00 / 1.19 / 1.27 ms** | **1.01 / 3.10 / 11.76 ms** |
| **Pedals rate** | 247 /s | **247 /s** | **240–247 /s** |
| **Pedals gap** (p50 / p90 / p99) | 4.00 / 4.02 / 5.01 ms | **4.00 / 4.02 / 5.22 ms** | **3.91 / 6.81 / 17.72 ms** |

Methodology and raw logs: [docs/logs/latency.md](docs/logs/latency.md) · Architecture: [docs/architecture/design.md](docs/architecture/design.md).

## Scope

Supports Full/Low-Speed USB (12 Mbps): HID controllers, DirectInput8 FFB, vendor HID feature channels, keyboards/mice, and bulk storage (1 hub + 2–3 devices). No High-Speed (480 Mbps), isochronous audio/video, or cascaded hubs.

## Quick Start (Windows)

**Hardware:** `ESP32-S3-N16R8`, W5500 SPI Ethernet (`3V3` only — **never `5V`**; `RST=9, CS=10, MOSI=11, SCLK=12, MISO=13, INT=14`, see [docs/hardware.md](docs/hardware.md)), and a USB hub on `USB` (**if `USB-OTG` is bridged, never plug `USB` into a PC**).

### 1. Build & Flash ([ESP-IDF v6.1](https://docs.espressif.com/projects/esp-idf/en/latest/esp32s3/get-started/))

```powershell
. "$HOME\esp\esp-idf\export.ps1"
idf.py build
idf.py -p COM4 flash
python tools/serial_log.py 10 COM4   # prints board IP
```

> **Wi-Fi mode:** copy `main/secrets.example.h` → `main/secrets.h`, set `CONFIG_IPUSB_NET_WIFI=y` in `sdkconfig.defaults`, delete `sdkconfig`, and rebuild. Optional PC→board QoS (elevated PowerShell):
> `New-NetQosPolicy -Name "esp-ipusb" -IPProtocolMatchCondition TCP -IPDstPortStart 3240 -IPDstPortEnd 3240 -DSCPAction 46`

### 2. Attach on Windows ([usbip-win2](https://github.com/vadimgrn/usbip-win2))

```powershell
& "C:\Program Files\USBip\usbip.exe" list -r 192.168.86.56
& "C:\Program Files\USBip\usbip.exe" attach -r 192.168.86.56 -b 1-1.2
& "C:\Program Files\USBip\usbip.exe" attach -r 192.168.86.56 -b 1-1.3
& "C:\Program Files\USBip\usbip.exe" detach -p 1
```

Measure live report cadence: `python tools/report_rate.py --all simagic 10`

## Docs & License

- [docs/hardware.md](docs/hardware.md) · [docs/architecture/design.md](docs/architecture/design.md) · [docs/architecture/usb-host-limits.md](docs/architecture/usb-host-limits.md) · [docs/logs/](docs/logs/) · [MIT License](LICENSE)
