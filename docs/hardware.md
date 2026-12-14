# Hardware

What the firmware runs on and what it has been tested with. USB IDs are given so a device can be recognised in the board's log or under `/sys/bus/usb/devices/`.

## Board

ESP32-S3-N16R8 dev board (16 MB flash, 8 MB octal PSRAM) with two USB-C ports:

- **`COM` goes to the PC.** It is a CH343 USB-UART bridge (`/dev/ttyACM0` on Linux) used for flashing, logs and power.
- **`USB` goes to the hub.** It is the chip's native USB (GPIO19/20), run in host mode. The `USB-OTG` solder jumper on the back of the board is bridged so that this port puts out 5 V.

**With the jumper bridged, never plug the `USB` port into a PC.** Both sides would drive 5 V onto the same line.

## Network

The transport is selected at compile time (`CONFIG_IPUSB_NET_ETH` by default, or `CONFIG_IPUSB_NET_WIFI`), with the hostname `esp-ipusb`:

- **Ethernet (default):** A USR-ES1 / mini W5500 SPI Ethernet module (2×6 header) wired to SPI2's native IOMUX pins at 40 MHz. **This module has no onboard 3.3 V regulator: connect `V` to `3V3`, never to `5V`.**

| W5500 pin | ESP32-S3 pin | Signal |
| --- | --- | --- |
| `V` | `3V3` | 3.3 V power |
| `G` | `GND` | Ground |
| `RST` | GPIO 9 | Hardware reset (active low) |
| `CS` | GPIO 10 | SPI2 CS |
| `MO` | GPIO 11 | SPI2 MOSI |
| `SCK` | GPIO 12 | SPI2 SCLK |
| `MI` | GPIO 13 | SPI2 MISO |
| `INT` | GPIO 14 | Interrupt (active low) |
| `NC` | *(unconnected)* | Not connected |

- **Wi-Fi (optional):** 2.4 GHz only (the ESP32-S3 has no 5 GHz radio), configured via `main/secrets.h`.

## Target rig

A sim racing rig on its own powered hub:

- **Hub:** VIA Labs `2109:2813`. It is two 4-port chips in cascade: the second chip sits on port 4 of the first. The firmware turns the second chip away (see [usb-host-limits.md](architecture/usb-host-limits.md)), so **devices must be on the first chip's ports, 1 to 3**.
- **Wheelbase:** Simagic Alpha Mini `0483:0522`. Full speed, one HID interface, interrupt IN `0x81` and interrupt OUT `0x01`, both 1 ms, 64-byte packets. On hub port 2, so the board exports it as `1-1.2`.
- **Pedals:** Heusinkveld Sim Pedals Sprint `30b7:1001`. Full speed, one HID interface, interrupt IN `0x81`, 2 ms. On hub port 3, exported as `1-1.3`.

Linux exposes no force feedback for this wheelbase, so force feedback (the interrupt OUT endpoint) can only be tested from Windows.

Do not update the wheelbase's or pedals' firmware, or change their settings, through the board.

## Development hub

A cheap hub with two thumb drives (`05e3:0741` on port 2, Kingston `0951:1665` on port 3), used to bring up enumeration and bulk transfers. Their contents are disposable.
