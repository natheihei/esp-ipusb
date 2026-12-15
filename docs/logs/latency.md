# Latency log

How often input reports reach the PC, direct and through the board. The number that matters for the rig is the gap between consecutive reports while a control is moving.

## Method

- `python3 tools/report_rate.py <name part> [seconds]` on the PC, reading the device's `/dev/input/eventN`. It prints reports per second and the median, 90%, 99%, 99.9% and maximum gap.
- **The control has to be moving** for the whole run. At rest the input layer produces no events. The 99.9% and maximum figures include moments the control was briefly still (a pedal at its end stop, the wheel reversing), so compare medians and 90% values.
- **The tool zeroes the axes' input "fuzz" for the run and restores it.** Linux's default fuzz (255 on the steering axis, 15 on the pedal axes) swallows most reports. Before the tool did this, the 1 ms wheelbase read as 211 reports/s with a 4 ms median gap; that figure was an artifact and is not in the table.
- Setup: PC wired on `192.168.86.0/24`, board on Wi-Fi channel 1 at about -27 dBm, firmware in plain pass-through. Rig as in [../hardware.md](../hardware.md).

## Results

Gaps are median / 90% / 99% in ms.

| Run | Wheelbase reports/s | Wheelbase gaps | Pedals reports/s | Pedals gaps |
| --- | --- | --- | --- | --- |
| Direct to the PC (2026-12-05) | 953 | 1.00 / 1.00 / 2.00 | 246 | 4.00 / 4.09 / 6.01 |
| Through the board, Wi-Fi, 10 s (2026-12-05) | 112 | 7.47 / 12.63 / 24.86 | 99 | 8.42 / 13.86 / 34.92 |
| Through the board, Wi-Fi, 5 s (2026-12-05, end of robustness run) | 152 | 5.29 / 9.72 / 26.98 | 129 | 6.17 / 11.78 / 23.96 |
| Through the board, Ethernet W5500 baseline, 10 s (2026-12-14) | 201 | 5.00 / 6.25 / 8.04 | 132 | 6.05 / 11.97 / 35.93 |
| Through the board, Ethernet W5500 tuned, Linux, 10 s (2026-12-14) | 237 | 4.00 / 4.41 / 8.04 | 186 | 4.00 / 6.67 / 33.46 |
| Through the board, Ethernet W5500 tuned, Windows (`usbip-win2`), dual-device, 15 s (2026-12-15) | 231 | 4.22 / 7.09 / 8.66 | 217 | 4.21 / 6.93 / 8.70 |
| Through the board, Ethernet W5500 tuned, Windows (`usbip-win2`), wheelbase only, 10 s (2026-12-15) | 422 | 2.71 / 3.62 / 4.28 | — | — |
| Windows dual-device + 60 Hz FFB (`ep01` OUT), 15 s (2026-12-15) | 192 | 5.10 / 8.27 / 10.27 | 185 | 5.25 / 8.27 / 10.93 |
| Windows dual-device + max-rate FFB (`ep01` OUT), 15 s (2026-12-15) | 180 | 5.39 / 9.26 / 10.73 | 173 | 5.87 / 8.25 / 10.57 |

Force feedback (`ep01` Interrupt OUT, DirectInput8 `SetParameters` toggling ±0.5% Constant Force, 21 B HID PID reports, 1 packet per call, 0 errors across all runs):

| Windows FFB run (2026-12-15) | FFB updates/s | `SetParameters` RTT (min / p50 / p90 / p99 ms) | Concurrent HID IN |
| --- | --- | --- | --- |
| Wheelbase only, max rate (10 s, 1,414 ok) | 141.1 | 4.86 / 6.97 / 8.24 / 9.59 | Wheelbase 284/s (`3.65 / 5.49 / 6.59 ms`) |
| Dual-device, 60 Hz paced (15 s, 901 ok) | 59.9 | 6.14 / 10.24 / 12.01 / 13.33 | Wheelbase 192/s + Pedals 185/s |
| Dual-device, max rate (15 s, 1,346 ok) | 89.5 | 5.06 / 11.13 / 12.62 / 13.94 | Wheelbase 180/s + Pedals 173/s |

Ping from the PC to the board:

- **Wi-Fi (2026-12-05):**
  - Before anything was attached, 20 packets: 2.6 ms minimum, 6.1 ms average, 29 ms maximum.
  - While both devices were attached, 300 packets: 3.9 ms minimum, 5.5 ms median, 11.1 ms at 90%, 20.1 ms at 99%.
- **Ethernet W5500 baseline (2026-12-14, 20 MHz SPI, `-Og`, stock `espressif/wiznet_common` 1.1.0 `INTLEVEL=0xFFFF`):**
  - Before anything was attached, 20 packets: 1.84 ms minimum, 2.45 ms average, 4.44 ms maximum.
  - While both devices were attached (both actively polling), 300 packets: 2.53 ms minimum, 4.06 ms median, 5.65 ms at 90%, 7.17 ms at 99%, 8.35 ms maximum.
- **Ethernet W5500 tuned (2026-12-14, Linux, 40 MHz SPI, `-O2`, `spi_device_acquire_bus`, `INTLEVEL=0x0180`, lwIP pinned to core 0):**
  - Before anything was attached, 20 packets: 1.89 ms minimum, 2.22 ms average, 4.38 ms maximum.
  - While both devices were attached (both actively polling), 300 packets: 1.85 ms minimum, 3.67 ms median, 5.08 ms at 90%, 6.65 ms at 99%, 8.20 ms maximum.
- **Ethernet W5500 tuned (2026-12-15, Windows `usbip-win2`, `IcmpSendEcho`):**
  - Idle (nothing attached), 100 packets: 1.94 ms minimum, 2.43 ms median, 2.65 ms at 90%, 4.23 ms at 99% (gateway `192.168.86.1`: 1.22 / 2.33 / 3.74 ms).
  - Dual-device attached (both actively polling, `zero-copy`), 300 packets: 4.29 ms minimum, 8.11 ms median, 9.99 ms at 90%, 13.91 ms at 99%, 19.09 ms maximum (1 lost). `low-latency` mode measured identically (8.06 / 10.06 / 12.99 ms).

## What they show

- **The Wi-Fi round trip is most of each gap.** The median gap through the board (5.3 to 7.5 ms) is close to the median ping (5.5 ms). This is one report per round trip, as the design predicts.
- **Signal strength is not the cause**: -27 dBm is as strong as it gets.
- **Tuned W5500 Ethernet reaches the pedals' native 4.00 ms median** and brings the wheelbase to 4.00 ms median / 4.41 ms at 90% (down from 7.47 / 12.63 ms over Wi-Fi), with a repeat 10 s run giving 236/s (`4.00 / 4.40 / 8.48 ms`) on wheelbase and 194/s (`4.00 / 5.73 / 34.27 ms`) on pedals.
- **Where the remaining ~4 ms goes on Ethernet:**
  - Switching to `-O2`, 40 MHz SPI2 (native IOMUX), `spi_device_acquire_bus`, `SPI_TRANS_USE_TXDATA/RXDATA` for `<= 4` B register ops, and overriding `espressif/wiznet_common`'s `INTLEVEL` (`0xFFFF` / ~1.75 ms) to `0x0180` (~10 µs) cut per-SPI-op time from ~51 µs to ~20–26 µs (0.29 ms RX frame, 0.29 ms TX frame, ~0.67 ms ESP32 turnaround).
  - Under simultaneous dual-device polling (~245/s wheelbase + ~240/s pedals), the board's own microsecond split was ~1.2 ms USB + ~0.7–0.9 ms `send()` + ~2.1 ms network turnaround.
  - Pinging the local gateway (`192.168.86.1`) from the same PC NIC (`enp6s0`, Realtek RTL8125B on an unmanaged switch) measured 1.16–2.04 ms (min/avg), so ~1.2–1.5 ms of the remaining RTT sits on the PC/switch side rather than the ESP32.
- **The pedals deliver a changed value every 4 ms** even plugged straight in, although their endpoint is polled every 2 ms. So 4 ms is the floor for them.
- **The wheelbase reports continuously, not only on change.** With its input device open it completes about 150 transfers a second through the board at rest over Wi-Fi, and ~245/s on tuned W5500 Ethernet (the board's 5 s stats line). With the input device closed, Linux does not poll at all.
- A first direct pedal run read 231 reports/s with a 99% gap of 12 ms and a maximum of 42 ms; the pedal sat still at an end stop for part of it. The steadier second run is the one in the table.
- **Windows (`usbip-win2`) pipelines 2 interrupt-IN URBs per endpoint** (`hidusb.sys`), unlike Linux `usbhid` (1 URB in flight). With only the wheelbase attached, pipelining hides network RTT behind USB polling and nearly doubles report rate from 237/s (4.00 ms) on Linux to **422/s (2.71 ms median / 3.62 ms at 90%)**.
- **Shared ~450 transfers/s W5500/lwIP ceiling under dual-device + FFB load:** With both wheelbase and pedals attached on Windows (plus SimPro Manager background `ep00` polling), total completed USB/IP transfers stay flat at ~437–450/s across every workload (idle dual-device: 231 + 217 = 448/s; 60 Hz FFB: 192 + 185 + 60 = 437/s; max-rate FFB: 180 + 173 + 90 = 443/s; wheelbase-only + max-rate FFB: 284 + 141 = 425/s). Loaded ICMP ping doubles from ~3.7 ms (Linux, 2 concurrent URBs) to ~8.1 ms (Windows, 4 concurrent URBs).
- **`usbip-win2` `--receive-mode low-latency` vs `zero-copy`:** No measurable difference (< 0.05 ms on both HID IN and FFB OUT); the bottleneck is the ESP32/W5500 round-trip budget, not Windows socket copies.
- **ESP32-S3 DWC2 frame-boundary stall diagnosed and fixed (`main/usbh.c`):** Guarding only `INTR` channels within ±20 µs still stalled after ~16 minutes of SimPro background polling (and in 194 s under 52/s `EP0` stress); a live DWC2 register dump caught `CH2` (`1-1.2 EP0 CTRL` SETUP stage, `q0 = 0x87000008`, `HCDMAB = 0x00000000`) freezing the Scatter/Gather DMA scheduler across all channels while SOFs/AHB/FIFOs stayed healthy. Extending the pure-IRAM guard (`[~83 µs pre-SOF, 25 µs post-SOF]`, zero flash calls before `HCCHAR.ChEna = 1` / `ChDis = 1`) to **all** channel types (`CTRL`, `BULK`, `INTR`, `ISOC`) passed a 10-minute torture soak of the exact reproducer (**29,775** `EP0` string-descriptor reads + **36,030** 60 Hz FFB `ep01` OUT packets + **~199,000** dual-device `ep81` IN reports = ~328,000 channel activations, 43,689 guarded boundary hits, 0 timeouts, 0 errors, 0 stalls) with no measurable latency change (`234/s` wheelbase `4.27 / 6.29 ms`, `224/s` pedals `4.12 / 6.42 ms`).

## Not measured yet

- **Ethernet robustness run** (`tools/robustness_test.sh` over W5500).
- **Direct-to-Windows HID / FFB baseline** (comparing `SetParameters` overhead against direct USB on the same Windows host).

## Changelog

- 2026-12-05: First direct baselines. Wheelbase baseline redone after the tool learned to zero fuzz.
- 2026-12-05: First run through the board over Wi-Fi, with ping alongside.
- 2026-12-05: Added the 5 s check from the end of the robustness run.
- 2026-12-14: First W5500 Ethernet baseline (20 MHz SPI, `-Og`, stock `INTLEVEL=0xFFFF`) and tuned W5500 run (40 MHz SPI, `-O2`, `spi_device_acquire_bus`, `INTLEVEL=0x0180`, lwIP on core 0).
- 2026-12-15: Windows (`usbip-win2`) W5500 Ethernet dual-device, single-device, `low-latency` vs `zero-copy`, and DirectInput8 FFB (`ep01` OUT) latency and load runs.
