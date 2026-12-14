# esp-ipusb

Firmware that turns an ESP32-S3 dev board into a USB/IP server. Plug a USB hub into the board, and the devices behind the hub appear on a PC elsewhere on the network as if they were plugged into it.

It is built for a sim racing rig (a wheelbase and pedals), where latency matters far more than bandwidth. It speaks the standard USB/IP protocol, so the PC needs no custom driver: Linux uses the stock `usbip` tool.

## Status

Working over W5500 Ethernet (default) and Wi-Fi with a Linux client:

- Device list and attach, for each device behind the hub separately.
- HID devices (interrupt IN): a wheelbase and pedals show up as joysticks.
- Mass storage (bulk): a thumb drive mounts and passes a write/read-back check.
- Detaching, unplugging a device, and unplugging the whole hub while attached (verified over Wi-Fi).

How often input reports reach the PC while a control is moving, measured on the rig:

| | Direct to the PC | Through the board, Wi-Fi | Through the board, Ethernet |
| --- | --- | --- | --- |
| Wheelbase, reports per second | 953 | 112 | 237 |
| Wheelbase, gap between reports (median / 90%) | 1.00 / 1.00 ms | 7.47 / 12.63 ms | 4.00 / 4.41 ms |
| Pedals, reports per second | 246 | 99 | 186 |
| Pedals, gap between reports (median / 90%) | 4.00 / 4.09 ms | 8.42 / 13.86 ms | 4.00 / 6.67 ms |

Each report costs one network round trip, which is most of the gap. The method and the full figures are in [docs/logs/latency.md](docs/logs/latency.md).

### Ethernet latency optimizations

Compared to the initial W5500 bring-up (20 MHz SPI, stock `espressif/wiznet_common` SPI driver, default `-Og`, unpinned lwIP), the following changes cut ESP32 SPI overhead roughly in half (`~51 µs/op` → `~20–26 µs/op`, `~0.67 ms` ESP32 RX + lwIP + TX turnaround):

- **40 MHz SPI2 on native IOMUX pins (`10–13`):** doubled the SPI clock from 20 MHz using an exact 80 MHz / 2 divider without GPIO-matrix delay.
- **Custom low-overhead SPI driver (`main/net.c`):** acquires the SPI2 bus once at init (`spi_device_acquire_bus`, since W5500 is the only device on SPI2) and uses `SPI_TRANS_USE_TXDATA` / `SPI_TRANS_USE_RXDATA` for `<= 4`-byte register accesses to avoid per-op DMA setup.
- **`INTLEVEL` hold-off override (`0xFFFF` → `0x0180`):** `espressif/wiznet_common` sets W5500 `INTLEVEL` to `0xFFFF` (~1.75 ms interrupt re-assert delay); intercepting that single register write cuts the hold-off to ~10 µs without patching `managed_components/`.
- **`-O2` compiler optimization (`CONFIG_COMPILER_OPTIMIZATION_PERF=y`):** replaces ESP-IDF's default `-Og` debug build, cutting `spi_master` per-call overhead.
- **Core isolation:** pinned both the W5500 RX task (`ETH_MAC_FLAG_PIN_TO_CORE`) and lwIP (`CONFIG_LWIP_TCPIP_TASK_AFFINITY_CPU0=y`) to core 0, leaving core 1 exclusively for USB and USB/IP.

Measured improvement (initial W5500 → tuned W5500):

- **Wheelbase (`1-1.2`):** `201/s` (`5.00 / 6.25 ms` median / 90%) → **`237/s` (`4.00 / 4.41 ms`)** *(Wi-Fi: `112/s`, `7.47 / 12.63 ms`)*
- **Pedals (`1-1.3`):** `132/s` (`6.05 / 11.97 ms`) → **`186/s` (`4.00 / 6.67 ms`)**, reaching direct USB's native `4.00 ms` median *(Wi-Fi: `99/s`, `8.42 / 13.86 ms`)*
- **Loaded ping (300 packets, median / 90% / 99%):** `4.06 / 5.65 / 7.17 ms` → **`3.67 / 5.08 / 6.65 ms`** *(Wi-Fi: `5.5 / 11.1 / 20.1 ms`)*

Not there yet:

- Windows (usbip-win2) and force feedback, which is untested.

Not supported: high-speed devices, isochronous transfers (audio, webcams), and a hub behind the hub. The controller has 8 channels, which is enough for a hub and two or three simple devices.

## What you need

- An ESP32-S3 dev board with two USB ports and PSRAM (developed on an ESP32-S3-N16R8).
- A USB hub, preferably powered, with full-speed devices on it.
- [ESP-IDF](https://docs.espressif.com/projects/esp-idf/en/latest/esp32s3/get-started/) v6.1.
- A Linux PC with `usbip` and the `vhci-hcd` kernel module.

## Wiring

- The board's `COM` port goes to the PC, for flashing, logs and power.
- The board's `USB` port goes to the hub. For it to power the hub, the `USB-OTG` solder jumper on the board has to be bridged.
- For Ethernet (default), wire a W5500 module to `3V3`, `GND`, and GPIOs `9–14` (`RST=9`, `CS=10`, `MOSI=11`, `SCLK=12`, `MISO=13`, `INT=14`). See [docs/hardware.md](docs/hardware.md) for the full table and the 3.3 V power warning.

**Once the `USB-OTG` jumper is bridged, never plug the `USB` port into a PC.** Details are in [docs/hardware.md](docs/hardware.md).

## Build and flash

The firmware builds for W5500 Ethernet by default (`CONFIG_IPUSB_NET_ETH=y` in `sdkconfig.defaults`).

```bash
. ~/esp/esp-idf/export.sh
idf.py build
idf.py -p /dev/ttyACM0 flash
```

To build for Wi-Fi instead, copy `main/secrets.example.h` to `main/secrets.h` (ignored by git, 2.4 GHz network), then switch `Network transport` to `Wi-Fi station` under `esp-ipusb` in `idf.py menuconfig` (or set `CONFIG_IPUSB_NET_WIFI=y` in `sdkconfig.defaults` and delete `sdkconfig`).

The board prints its address on the serial port once the link is up (`net: Ethernet up, address ...` or `net: Wi-Fi up, address ...`):

```bash
python tools/serial_log.py 10
```

## Attach a device from Linux

```bash
sudo modprobe vhci-hcd
usbip list -r <board ip>
sudo usbip attach -r <board ip> -b 1-1.2
```

`1-1.2` is the device on hub port 2. To let go of it again:

```bash
usbip port
sudo usbip detach -p <port>
```

## Documentation

- [docs/hardware.md](docs/hardware.md): the board, the wiring, and the devices it was tested with.
- [docs/architecture/](docs/architecture/): why it is built the way it is, and the limits of the USB host stack.
- [docs/logs/](docs/logs/): measurements and test runs.
- [AGENTS.md](AGENTS.md): how to work in this repository.

## License

Released under the [MIT License](LICENSE).
