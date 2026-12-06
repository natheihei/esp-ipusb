# esp-ipusb

Firmware that turns an ESP32-S3 dev board into a USB/IP server. Plug a USB hub into the board, and the devices behind the hub appear on a PC elsewhere on the network as if they were plugged into it.

It is built for a sim racing rig (a wheelbase and pedals), where latency matters far more than bandwidth. It speaks the standard USB/IP protocol, so the PC needs no custom driver: Linux uses the stock `usbip` tool.

## Status

Working over Wi-Fi with a Linux client:

- Device list and attach, for each device behind the hub separately.
- HID devices (interrupt IN): a wheelbase and pedals show up as joysticks.
- Mass storage (bulk): a thumb drive mounts and passes a write/read-back check.
- Detaching, unplugging a device, and unplugging the whole hub while attached.

How often input reports reach the PC while a control is moving, measured on the rig:

| | Direct to the PC | Through the board, Wi-Fi | Through the board, Ethernet |
| --- | --- | --- | --- |
| Wheelbase, reports per second | 953 | 112 | TODO |
| Wheelbase, gap between reports (median / 90%) | 1.00 / 1.00 ms | 7.47 / 12.63 ms | TODO |
| Pedals, reports per second | 246 | 99 | TODO |
| Pedals, gap between reports (median / 90%) | 4.00 / 4.09 ms | 8.42 / 13.86 ms | TODO |

Over Wi-Fi each report costs one network round trip, which is most of the gap. The method and the full figures are in [docs/logs/latency.md](docs/logs/latency.md).

Not there yet:

- Wired Ethernet (W5500), which is expected to bring the gaps near the direct figures.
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

**Once that jumper is bridged, never plug the `USB` port into a PC.** Details are in [docs/hardware.md](docs/hardware.md).

## Build and flash

```bash
cp main/secrets.example.h main/secrets.h    # then put your Wi-Fi name and password in it
. ~/esp/esp-idf/export.sh
idf.py build
idf.py -p /dev/ttyACM0 flash
```

`main/secrets.h` is ignored by git. The Wi-Fi network has to be 2.4 GHz.

The board prints its address on the serial port once it has joined (`net: Wi-Fi up, address ...`):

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
