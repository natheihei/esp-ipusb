# esp-ipusb

Firmware for an ESP32-S3 dev board that serves the USB devices behind a hub over the network, using the standard USB/IP protocol, so they appear on a PC as if plugged into it. The target is a sim racing rig (wheelbase and pedals), where **latency matters far more than bandwidth**.

One ESP-IDF application, plus a few test tools that run on the PC.

## Where things stand

Build order, with what is done:

1. ~~Toolchain, flash, enumerate hub and devices on the board alone~~
2. ~~Wi-Fi, USB/IP device list and attach, control transfers~~
3. ~~Bulk transfers: mount a thumb drive~~
4. ~~Interrupt transfers on the real rig, measured against a direct connection~~
5. ~~Detach, unplug and re-attach on the real rig~~
6. ~~W5500 Ethernet in place of Wi-Fi, measured~~ (compile-time switch `CONFIG_IPUSB_NET_ETH` / `CONFIG_IPUSB_NET_WIFI`; Ethernet robustness run still to do).
7. **Next: Windows (usbip-win2)**, including force feedback.

Never exercised: a stalled bulk or interrupt endpoint, and interrupt OUT (force feedback). The results so far are in `docs/logs/`.

## Directory index

Run every command from the repository root.

| Path | Role | Key commands |
| --- | --- | --- |
| `main/` | The firmware. `main.c` starts the three parts below. | `idf.py build`, `idf.py -p /dev/ttyACM0 flash` |
| `main/net.c` | Brings the network up: W5500 SPI Ethernet (`CONFIG_IPUSB_NET_ETH`, default) or Wi-Fi station (`CONFIG_IPUSB_NET_WIFI`, power save off, reconnects forever). | |
| `main/Kconfig.projbuild` | Compile-time transport choice (`CONFIG_IPUSB_NET_ETH` / `CONFIG_IPUSB_NET_WIFI`). | |
| `main/usbh.c` | USB host task, and the client task that keeps the table of devices behind the hub. Reserves a device for one network client. | |
| `main/usbip.c` | The USB/IP server: listener, one session per attached device, transfers. | |
| `main/secrets.h` | Wi-Fi name and password. Local, ignored by git, made from `secrets.example.h`. | |
| `tools/serial_log.py` | Prints the board's serial log without an interactive terminal. | `python tools/serial_log.py [--no-reset] [--stamp] [seconds]` |
| `tools/report_rate.py` | On the PC: gaps between an input device's reports while it is moving. | `python3 tools/report_rate.py simagic 10` |
| `tools/robustness_test.sh` | On the PC: guided detach and unplug run with PASS/FAIL checks. A person has to start it (it needs `sudo` and asks them to unplug things). | `tools/robustness_test.sh [board ip]` |
| `sdkconfig.defaults` | The configuration to edit. | |
| `dependencies.lock` | Pins the managed component versions (`espressif/usb`, `espressif/w5500`). Generated, but committed. | |
| `docs/` | See "Documentation" below. | |
| `logs/` | Raw output of test runs. Ignored by git. | |
| `build/`, `managed_components/`, `sdkconfig` | Generated. Ignored by git. | |

## Commands

ESP-IDF v6.1.1 is expected in `~/esp/esp-idf`, with its tools in `~/.espressif`. The USB host stack is not part of ESP-IDF 6; it is the managed component `espressif/usb` (`main/idf_component.yml`), downloaded into `managed_components/` on the first build.

```bash
. ~/esp/esp-idf/export.sh                  # once per shell
idf.py build
idf.py -p /dev/ttyACM0 flash
python tools/serial_log.py 10              # reset the board and print 10 s of log
python tools/serial_log.py --no-reset 10   # listen to a running board
idf.py -p /dev/ttyACM0 monitor             # interactive; needs a real terminal
```

On the PC:

```bash
sudo modprobe vhci-hcd                     # the client side; usbip-host is not needed
usbip list -r <board ip>                   # no root needed
sudo usbip attach -r <board ip> -b 1-1.3
usbip port                                 # what is attached
sudo usbip detach -p 0
```

- `serial_log.py` needs pyserial, which the ESP-IDF Python environment has. `report_rate.py` and `robustness_test.sh` use the system's `python3` and `bash`.
- After changing `sdkconfig.defaults`, delete `sdkconfig` so it is regenerated. Or use `idf.py menuconfig` and then `idf.py save-defconfig`.
- The board logs its address as `net: Ethernet up, address ...` (or `net: Wi-Fi up, address ...`).

## Boundaries

- **`net.c` is the only file that knows the transport.** `usbip.c` uses lwIP sockets and nothing from Wi-Fi. The switch to W5500 Ethernet belongs in `net.c` and must not reach into the server.
- **`usbh.c` owns the devices.** It opens, closes, claims and releases them and keeps the device table. `usbip.c` gets a device only through `usbh_export` and gives it back with `usbh_unexport`; in between it submits transfers on that device and never opens or closes one.
- **Network (W5500 / Wi-Fi) and lwIP run on core 0, every USB and USB/IP task on core 1.** Pin new tasks accordingly.
- **The wire format is not ours to change.** Clients are the stock Linux `usbip` and, later, usbip-win2.
- **`tools/` runs on the PC**, never on the board, and shares no code with `main/`.

## Rules

- **Never print or quote `main/secrets.h`.** To check that it has been filled in, count the placeholders: `grep -c CHANGE_ME main/secrets.h`.
- **Opening the serial port can reset the board**, which drops every attached client mid-transfer. The kernel asserts DTR and RTS on open, and releasing DTR before RTS pulls the reset line. `serial_log.py --no-reset` releases them in the safe order. Anything else that opens `/dev/ttyACM0` (a plain pyserial open, `cat`, flashing) resets it.
- **With the board's `USB-OTG` jumper bridged, its `USB` port must never be plugged into a PC.** See `docs/hardware.md`.
- **Do not update the wheelbase's or pedals' firmware or change their settings through the board.**
- Keep the latency rules in `docs/architecture/design.md` when changing the firmware.
- When a change affects commands, layout or one of the documented limits, update the doc that describes it in the same change.

## Documentation

- `README.md`: public overview and quickstart.
- `docs/hardware.md`: the board, its wiring, the rig and the development hub, with USB IDs and hub ports.
- `docs/architecture/design.md`: the design decisions, the latency rules, how a transfer is carried, and why interrupt polls are passed straight through.
- `docs/architecture/usb-host-limits.md`: what the controller and Espressif's host stack cannot do, checked against `espressif/usb` 1.6.1, and what the firmware does about each. Read it before touching `usbh.c` or adding devices.
- `docs/logs/`: measured results. Each log ends with a changelog; add to the log and its changelog when a run is repeated.
  - `latency.md`: gaps between input reports, direct and through the board.
  - `bulk-transfer.md`: thumb drive correctness and throughput.
  - `robustness.md`: detach and unplug runs.
  - `raw/`: raw logs of the runs worth keeping. `tools/robustness_test.sh` writes to `logs/`; copy a run here when it is worth keeping.

## This development machine

- `sudo` asks for a password, so an agent cannot run the `sudo` lines. Give them to the user to run, with full paths.
- The PC is wired on `192.168.86.0/24`. The board last got `192.168.86.56` over Ethernet (`192.168.86.37` over Wi-Fi).
- There is no `lsusb`; read `/sys/bus/usb/devices/` instead. `usbip` is usbip-utils 2.0.
- Serial access works because the user is in the `uucp` group.
