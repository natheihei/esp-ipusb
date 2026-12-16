# esp-ipusb

Low-latency USB/IP firmware for an **ESP32-S3 + W5500 Ethernet** board. Plug a USB hub into the board, and the devices behind it appear on a Windows PC anywhere on your LAN as if plugged directly into the PC.

Built for a **sim racing rig** (1,000 Hz force-feedback wheelbase, wireless steering wheel, and pedals), where sub-millisecond input cadence matters far more than bulk bandwidth. It speaks the standard USB/IP v1.1.1 protocol, works out of the box with [usbip-win2](https://github.com/vadimgrn/usbip-win2), and supports DirectInput8 force feedback (`ep01`) plus full vendor telemetry and configuration apps (such as Simagic SimPro Manager).

![esp-ipusb hardware architecture diagram](docs/images/setup-diagram.jpg)

## Latency

Measured on Windows (`tools/report_rate.py --all`, 10 s with both Simagic Alpha Mini and Heusinkveld Sim Pedals Sprint running simultaneously):

| Metric | Direct to PC (USB) | Over Ethernet (`esp-ipusb`) |
| --- | --- | --- |
| **Wheelbase report rate** | 1,000 /s | **978 /s** *(998 /s single-device)* |
| **Wheelbase gap** (median / 90% / 99%) | 1.00 / 1.01 / 1.04 ms | **1.00 / 1.19 / 1.27 ms** |
| **Pedals report rate** | 247 /s | **247 /s** |
| **Pedals gap** (median / 90% / 99%) | 4.00 / 4.02 / 5.01 ms | **4.00 / 4.02 / 5.22 ms** |

- With SimPro Manager actively polling wheelbase and wireless steering wheel Feature Reports in the background, wheelbase gaps remain **1.00 / 1.20 / 2.90 ms** (median / 90% / 99%).
- Continuous 1 ms TCP round-trip time to the board is **1.71 ms** (~0.85 ms one-way Ethernet transit).
- Full methodology, DirectInput8 force-feedback runs, and architecture details are in [docs/logs/latency.md](docs/logs/latency.md) and [docs/architecture/design.md](docs/architecture/design.md).

## Scope & Limits

- **Supported:** Full-Speed (12 Mbps) and Low-Speed USB devices — HID game controllers, DirectInput8 force feedback (Interrupt OUT), keyboards/mice, vendor HID control/feature channels, and bulk storage.
- **Not supported:** High-Speed (480 Mbps) devices, isochronous audio/video devices, and cascaded hubs. The ESP32-S3 USB host controller provides 8 channels (enough for one USB hub plus 2–3 devices).

## Quick Start (Windows)

### What You Need

- **ESP32-S3 dev board** with two USB-C ports and octal PSRAM (tested on `ESP32-S3-N16R8`)
- **W5500 SPI Ethernet module** (e.g. mini W5500 / USR-ES1)
- **Powered USB hub** (devices on ports 1–3)
- **Windows PC** with [usbip-win2](https://github.com/vadimgrn/usbip-win2) installed (`C:\Program Files\USBip\usbip.exe`) and [ESP-IDF v6.1](https://docs.espressif.com/projects/esp-idf/en/latest/esp32s3/get-started/) for building

### 1. Wiring

- **`COM` port** → PC (for flashing and serial logs) or a 5 V USB power adapter.
- **`USB` port** → USB hub. Bridge the board's `USB-OTG` solder jumper if the board needs to supply 5 V to the hub. **Once bridged, never plug the `USB` port into a PC.**
- **W5500 module** → `3V3` (**never `5V`**), `GND`, `RST=GPIO9`, `CS=GPIO10`, `MOSI=GPIO11`, `SCLK=GPIO12`, `MISO=GPIO13`, `INT=GPIO14`. See [docs/hardware.md](docs/hardware.md) for the full pinout.

### 2. Build & Flash

Open PowerShell in the repository root:

```powershell
. "$HOME\esp\esp-idf\export.ps1"
idf.py build
idf.py -p COM4 flash
python tools/serial_log.py 10 COM4
```

*(Replace `COM4` with your board's serial port.)* Once the link comes up, the board prints its IP address:

```text
net: Ethernet up, address 192.168.86.56, gateway 192.168.86.1
```

> Optional Wi-Fi mode: copy `main/secrets.example.h` to `main/secrets.h`, set `CONFIG_IPUSB_NET_WIFI=y` in `sdkconfig.defaults` (deleting `sdkconfig`), and rebuild.

### 3. Attach Devices on Windows

```powershell
# List devices behind the board's hub
& "C:\Program Files\USBip\usbip.exe" list -r 192.168.86.56

# Attach wheelbase (hub port 2) and pedals (hub port 3)
& "C:\Program Files\USBip\usbip.exe" attach -r 192.168.86.56 -b 1-1.2
& "C:\Program Files\USBip\usbip.exe" attach -r 192.168.86.56 -b 1-1.3

# Check attached ports or detach when done
& "C:\Program Files\USBip\usbip.exe" port
& "C:\Program Files\USBip\usbip.exe" detach -p 1
```

To verify live HID report cadence on Windows:

```powershell
python tools/report_rate.py --all simagic 10
```

## Documentation

- [docs/hardware.md](docs/hardware.md) — board pinout, W5500 wiring, and rig hardware details
- [docs/architecture/design.md](docs/architecture/design.md) — dual-core architecture, direct SPI FIFO, and 2-slot lossless USB pre-fetch
- [docs/architecture/usb-host-limits.md](docs/architecture/usb-host-limits.md) — ESP32-S3 USB host controller limits and DWC2 frame-boundary guard
- [docs/logs/](docs/logs/) — measured latency, bulk transfer, and robustness logs

## License

Released under the [MIT License](LICENSE).
