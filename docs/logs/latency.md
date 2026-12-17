# Latency log

How often input reports reach the PC, direct and through the board. The number that matters for the rig is the gap between consecutive reports while a control is moving.

## Method

- `python3 tools/report_rate.py [--all] <name part> [seconds]` on the PC, reading `/dev/input/eventN` on Linux or Win32 HID (`ctypes` overlapped `ReadFile`) on Windows. It prints reports per second and the median, 90%, 99%, 99.9% and maximum gap.
- **The control has to be moving** for default runs (on Windows, `--all` also measures raw HID report delivery at rest since the wheelbase and pedals transmit reports continuously). The 99.9% and maximum figures include moments a control was briefly still or an OS scheduling hiccup occurred, so compare medians, 90%, and 99% values.
- **On Linux the tool zeroes the axes' input "fuzz" for the run and restores it.** Linux's default fuzz (255 on the steering axis, 15 on the pedal axes) swallows most reports.
- Setup: PC (`Realtek RTL8125B` 2.5GbE) wired on `192.168.86.0/24`, rig as in [../hardware.md](../hardware.md).

## Results

Gaps are median / 90% / 99% in ms.

| Run | Wheelbase reports/s | Wheelbase gaps | Pedals reports/s | Pedals gaps |
| --- | --- | --- | --- | --- |
| Direct to the PC, Linux `evdev` (2026-12-05) | 953 | 1.00 / 1.00 / 2.00 | 246 | 4.00 / 4.09 / 6.01 |
| **Direct to the PC, Windows `--all`, 10 s dual (2026-12-16)** | **1000** | **1.00 / 1.01 / 1.04** | **247** | **4.00 / 4.02 / 5.01** |
| Through the board, Wi-Fi, 10 s (2026-12-05) | 112 | 7.47 / 12.63 / 24.86 | 99 | 8.42 / 13.86 / 34.92 |
| Through the board, Wi-Fi, 5 s (2026-12-05, end of robustness run) | 152 | 5.29 / 9.72 / 26.98 | 129 | 6.17 / 11.78 / 23.96 |
| Through the board, Ethernet W5500 baseline, 10 s (2026-12-14) | 201 | 5.00 / 6.25 / 8.04 | 132 | 6.05 / 11.97 / 35.93 |
| Through the board, Ethernet W5500 tuned, Linux, 10 s (2026-12-14) | 237 | 4.00 / 4.41 / 8.04 | 186 | 4.00 / 6.67 / 33.46 |
| Through the board, Ethernet W5500 tuned, Windows (`usbip-win2`), dual-device, 15 s (2026-12-15) | 231 | 4.22 / 7.09 / 8.66 | 217 | 4.21 / 6.93 / 8.70 |
| Through the board, Ethernet W5500 tuned, Windows (`usbip-win2`), wheelbase only, 10 s (2026-12-15) | 422 | 2.71 / 3.62 / 4.28 | — | — |
| Windows dual-device + 60 Hz FFB (`ep01` OUT), tuned W5500, 15 s (2026-12-15) | 192 | 5.10 / 8.27 / 10.27 | 185 | 5.25 / 8.27 / 10.93 |
| Windows dual-device + max-rate FFB (`ep01` OUT), tuned W5500, 15 s (2026-12-15) | 180 | 5.39 / 9.26 / 10.73 | 173 | 5.87 / 8.25 / 10.57 |
| **Through the board, Ethernet W5500 FIFO + pre-fetch, 10 s dual (`K=1`, 2026-12-16)** | **981** | **1.00 / 1.18 / 1.60** | **246** | **4.00 / 4.07 / 5.37** |
| **Through the board, Ethernet W5500 FIFO + pre-fetch, Windows usbip-win2 10 s dual (2026-12-16)** | **978** | **1.00 / 1.19 / 1.27** | **247** | **4.00 / 4.02 / 5.22** |
| **Through the board, Ethernet W5500 + usbip-win2 + SimPro Manager `ep 0` polling, 5 s (2026-12-16)** | **970** | **1.00 / 1.20 / 2.90** | **247** | **4.00 / 4.21 / 10.97** |
| **Through the board, Wi-Fi tuned (`AC_VO`, A-MPDU off, `7 dBm`, 1 ms anti-phase), Windows usbip-win2 10 s dual (2026-12-16)** | **638** | **1.01 / 3.10 / 11.76** | **240** | **3.91 / 6.81 / 17.72** |
| **Through the board, Wi-Fi tuned, Windows usbip-win2 7 s dual (2026-12-16)** | **654** | **1.02 / 3.10 / 11.65** | **247** | **3.91 / 6.54 / 16.10** |
| **Through the board, Wi-Fi tuned, Windows usbip-win2 8 s wheelbase only (2026-12-16)** | **592** | **1.06 / 3.35 / 11.82** | — | — |

Single-device 5 s runs on Windows (`tools/report_rate.py --all simagic 5`):
- **Direct physical USB (Windows xHCI):** **1000 reports/s** (`1.00 ms` median / `1.01 ms` at 90% / `1.03 ms` at 99% / `1.11 ms` at 99.9% / `1.15 ms` max).
- **Through the board (`usbip-win2`, both devices attached):** **998 reports/s** (`1.00 ms` median / `1.18 ms` at 90% / `1.25 ms` at 99% / `3.92 ms` at 99.9%). Board 5 s counter under dual load: `1-1.2 ep81 4976 ok` (**995.2/s**) and `1-1.3 ep81 1235 ok` (**247.0/s**).

Force feedback (`ep01` Interrupt OUT, DirectInput8 `SetParameters` toggling ±0.5% Constant Force, 21 B HID PID reports, 1 packet per call, 0 errors across all runs — measured on the 2026-12-15 tuned W5500 build prior to direct `GPSPI2` FIFO + pre-fetch):

| Windows FFB run (2026-12-15) | FFB updates/s | `SetParameters` RTT (min / p50 / p90 / p99 ms) | Concurrent HID IN |
| --- | --- | --- | --- |
| Wheelbase only, max rate (10 s, 1,414 ok) | 141.1 | 4.86 / 6.97 / 8.24 / 9.59 | Wheelbase 284/s (`3.65 / 5.49 / 6.59 ms`) |
| Dual-device, 60 Hz paced (15 s, 901 ok) | 59.9 | 6.14 / 10.24 / 12.01 / 13.33 | Wheelbase 192/s + Pedals 185/s |
| Dual-device, max rate (15 s, 1,346 ok) | 89.5 | 5.06 / 11.13 / 12.62 / 13.94 | Wheelbase 180/s + Pedals 173/s |

Ping / TCP round-trip from the PC to the board:

- **Wi-Fi (2026-12-05):**
  - Before anything was attached, 20 packets: 2.6 ms minimum, 6.1 ms average, 29 ms maximum.
  - While both devices were attached, 300 packets: 3.9 ms minimum, 5.5 ms median, 11.1 ms at 90%, 20.1 ms at 99%.
- **Ethernet W5500 baseline (2026-12-14, 20 MHz SPI, `-Og`, stock `espressif/wiznet_common` 1.1.0 `INTLEVEL=0xFFFF`):**
  - Before anything was attached, 20 packets: 1.84 ms minimum, 2.45 ms average, 4.44 ms maximum.
  - While both devices were attached (both actively polling), 300 packets: 2.53 ms minimum, 4.06 ms median, 5.65 ms at 90%, 7.17 ms at 99%, 8.35 ms maximum.
- **Ethernet W5500 tuned (2026-12-14, Linux, 40 MHz SPI via `spi_device_polling_transmit`, `-O2`, `INTLEVEL=0x0180`):**
  - Before anything was attached, 20 packets: 1.89 ms minimum, 2.22 ms average, 4.38 ms maximum; 1 ms-spaced TCP SYN RTT (100 packets): 2.87 ms minimum, 3.77 ms median, 4.01 ms at 90%, 4.96 ms at 99%.
  - While both devices were attached (both actively polling), 300 packets: 1.85 ms minimum, 3.67 ms median, 5.08 ms at 90%, 6.65 ms at 99%, 8.20 ms maximum.
- **Ethernet W5500 tuned (2026-12-15, Windows `usbip-win2`, `IcmpSendEcho`):**
  - Idle (nothing attached), 100 packets: 1.94 ms minimum, 2.43 ms median, 2.65 ms at 90%, 4.23 ms at 99% (gateway `192.168.86.1`: 1.22 / 2.33 / 3.74 ms).
  - Dual-device attached (both actively polling, `zero-copy`), 300 packets: 4.29 ms minimum, 8.11 ms median, 9.99 ms at 90%, 13.91 ms at 99%, 19.09 ms maximum (1 lost). `low-latency` mode measured identically (8.06 / 10.06 / 12.99 ms).
- **Ethernet W5500 direct `GPSPI2` FIFO + lwIP core locking + IRAM (2026-12-16):**
  - 1 ms-spaced TCP SYN RTT (100 packets): **1.20 ms minimum, 1.71 ms median, 1.90 ms at 90%**.
- **Wi-Fi tuned (`AC_VO`, A-MPDU off, static DMA buffers, `7 dBm` at `-17 dBm` RSSI, 2026-12-16):**
  - Continuous USB/IP `CMD_SUBMIT -> RET_SUBMIT` TCP RTT on channel 6 (`HT20, 11n`, shared mesh AP): **`1.42 ms` minimum, `2.13 ms` median, `4.94 ms` at 90%, `12.59 ms` at 99%** (`K=1`: 318/s; `K=2`: 661/s, `1.23 / 2.96 ms`; `K=4`: 840/s, `0.87 / 2.12 ms`; `K=8`: **920/s, `0.83 / 1.94 / 11.48 ms`**).

## What they show

- **Both devices now nearly match direct-to-PC Windows USB rates and jitter.** Measured apples-to-apples on the same Windows PC with `--all`, direct physical xHCI delivers `1000/s` (`1.00 / 1.01 / 1.04 ms`, `1.14 ms` max) on the wheelbase and `247/s` (`4.00 / 4.02 / 5.01 ms`) on the pedals; the earlier `953/s` (`2.00 ms` at 99%) Linux baseline was lower only because Linux `evdev` drops duplicate frames at steering reversals. Through the board over W5500 Ethernet, the wheelbase moves from `237/s` (`4.00 / 4.41 / 8.04 ms`) to **`978–998/s` (`1.00 / 1.19 / 1.27 ms` on `usbip-win2`, or `970/s` and `1.00 / 1.20 / 2.90 ms` while SimPro Manager polls `ep 0` Feature Reports every second)** — within ~0.2 ms of direct USB jitter at 90%/99% — and the pedals match direct USB at **`247/s` (`4.00 / 4.02 / 5.22 ms`)**.
- **Where the 4 ms → 1 ms improvement came from:**
  1. **Direct `GPSPI2` hardware-FIFO W5500 SPI driver (`main/net.c`):** Even with `SPI_TRANS_USE_TXDATA`/`RXDATA`, `spi_device_polling_transmit()` on a DMA-enabled SPI bus configured and reset GDMA on every 1–2 byte W5500 register access (~22 µs × ~20 SPI ops per RX+TX pair = ~580 µs) and heap-allocated bounce buffers for unaligned lwIP pbufs. Driving `GPSPI2`'s 64-byte FIFO directly from `IRAM_ATTR` helpers (`SPI_DMA_DISABLED`, half-duplex, `INTLEVEL=0x0040`) dropped register ops to ~1.2 µs and full RX+TX SPI time to ~75 µs.
  2. **lwIP core locking, 80 MHz QIO Flash / Octal PSRAM, 32 KB/64 KB caches, and IRAM hot paths (`sdkconfig.defaults`):** Removed two FreeRTOS task switches per packet on RX and TX, cutting continuous 1 ms TCP SYN RTT from `3.77 ms` to `1.71 ms`.
  3. **Decoupled per-session TX task (`usbip_tx`), internal-SRAM URB pool, and buffered socket reader (`main/usbip.c`):** Previously `usb_client` called blocking `send()` directly inside `xfer_cb()`, stalling USB completions for ~0.8–1.1 ms and causing missed 1 ms USB SOF frames even when multiple URBs (`K=4`) were queued (capping all endpoints combined at ~440–450 transfers/s). Offloading `send()` to `usbip_tx` (priority 19) below `usb_client` (priority 20) lets `xfer_cb` complete in microseconds.
  4. **Lossless double-buffered Interrupt IN pre-fetch (`main/usbip.c`):** Keeping two single-packet transfers armed in `hcd_dwc`'s hardware ISR double-buffer (`NUM_BUFFERS = 2`) with a 2-packet lossless staging ring runs the 1 ms USB poll in parallel with the Ethernet round trip instead of in series, eliminating the ~1.2 ms USB SOF wait without dropping packets.
- **ESP32-S3 DWC2 frame-boundary stall diagnosed and fixed (`main/usbh.c`):** Guarding all channel types (`CTRL`, `BULK`, `INTR`, `ISOC`) in pure IRAM (`[~83 µs pre-SOF, 25 µs post-SOF]`) immediately before `HCCHAR.ChEna = 1` / `ChDis = 1` passed a 10-minute concurrent `EP0` + 60 Hz FFB + dual-`INTR` torture soak (~328,000 channel activations, 0 timeouts, 0 errors, 0 stalls).
- **Wi-Fi median HID gap dropped from `7.47 ms` (`112/s`) to `1.01 ms` (`638–654/s` wheelbase + `240–247/s` native pedals, `1.29–1.32 ms` at 75%):**
  1. **Disabling 802.11n A-MPDU TX/RX + promoting sockets to WMM `AC_VO` (`IP_TOS = 0xe0`, `CWmin=3, CWmax=7`):** Controlled A/B testing showed `AMPDU=y` (`BA_WIN=6`, `AC_VI`) held single sub-100 B USB/IP packets for `6.53 ms` median (`15.51 ms` at 90%), whereas `AMPDU=n` + `AC_VO` + pre-allocated static internal-SRAM RX/TX DMA buffers (`25` RX, `24` TX) cut USB/IP TCP RTT to **`1.42 ms` min / `2.13 ms` median / `4.94 ms` at 90%**.
  2. **Adaptive close-range RF TX power (`main/net.c`):** At `-17 dBm` desk-hotspot proximity, `+20 dBm` TX saturated the AP's 2.4 GHz front-end LNA on 64-QAM (`MCS7`). Sweeping `20 → 13 → 11 → 7 → 5 dBm` bracketed a sharp optimum at **`7.0 dBm`** (`RSSI > -22 dBm`), lifting dual-device wheelbase rate from `424/s` (`1.55 / 5.62 ms`) to **`638–654/s` (`1.01 / 3.10 ms`)** while keeping full `20 dBm` at room/house distances.
  3. **1 ms anti-phase Interrupt IN reply pacing (`main/usbip.c`):** Because Windows `hidclass.sys` submits only `K = 2` concurrent ping-pong IRPs, any single Wi-Fi RTT spike `> 2 ms` previously caused both IRPs to drain from the staging ring `0.02 ms` apart (`44–49%` of all gaps `< 0.5 ms`) and stay permanently clumped in lockstep. Spacing same-endpoint twin replies to `1.00 ms` (`< 750 µs` guard) dropped `< 0.5 ms` clumping to **`4.7%`** and concentrated **`75.3%` of all wheelbase gaps inside `0.50–1.50 ms` centered at `1.01 ms`** (`0.81 ms` at 25%, `1.01 ms` median, `1.32 ms` at 75%). The remaining gap between `638–654/s` (`K=2`) and `1000/s` is strictly $K / \overline{\text{RTT}}$ from `hidclass.sys`'s 2-IRP window across shared 2.4 GHz channel-6 beacons (`K=8` reaches `920/s`).
- **The pedals deliver a report every 4 ms** (`247/s`) even plugged straight in, matching direct USB (`247/s`).
- **`usbip-win2` `--receive-mode low-latency` vs `zero-copy`:** No measurable difference (< 0.05 ms on both HID IN and FFB OUT).
- **Idle 1-second ICMP pings vs continuous 1 ms traffic:** Pings spaced 1 s apart occasionally show 10–19 ms spikes due to PC NIC (`Realtek RTL8125B`) idle power saving, which disappear completely once traffic flows at 1 ms intervals.

## Not measured yet

- **Ethernet robustness run** (`tools/robustness_test.sh` over W5500).
- **Force feedback (`ep01` OUT) RTT on the 2026-12-16 direct-FIFO + pre-fetch build** and direct-to-Windows `SetParameters` baseline.

## Changelog

- 2026-12-05: First direct baselines. Wheelbase baseline redone after the tool learned to zero fuzz.
- 2026-12-05: First run through the board over Wi-Fi, with ping alongside.
- 2026-12-05: Added the 5 s check from the end of the robustness run.
- 2026-12-14: First W5500 Ethernet baseline (20 MHz SPI, `-Og`, stock `INTLEVEL=0xFFFF`) and tuned W5500 run (40 MHz SPI, `-O2`, `spi_device_acquire_bus`, `INTLEVEL=0x0180`, lwIP on core 0).
- 2026-12-15: Windows (`usbip-win2`) W5500 Ethernet dual-device, single-device, `low-latency` vs `zero-copy`, and DirectInput8 FFB (`ep01` OUT) latency and load runs.
- 2026-12-16: Direct `GPSPI2` FIFO W5500 driver, lwIP core locking + IRAM + 80 MHz QIO/PSRAM caches, per-session `usbip_tx` + SRAM URB pool, lossless double-buffered Interrupt IN pre-fetch, Windows `usbip-win2` HID measurements (**1.00 ms median / 1.27 ms at 99%** under dual-device load, **2.90 ms at 99%** with SimPro Manager `ep 0` polling), and apples-to-apples direct Windows `--all` baseline (**1000/s, 1.00 / 1.01 / 1.04 ms** on wheelbase; **247/s, 4.00 / 4.02 / 5.01 ms** on pedals).
- 2026-12-16: Wi-Fi low-latency optimization (`AMPDU` off, WMM `AC_VO` `IP_TOS=0xe0`, `25`/`24` static Wi-Fi RX/TX SRAM DMA buffers, `64 KB` TCP windows + SACK + `50 ms` fast timer, FreeRTOS/Wi-Fi IRAM hot paths, adaptive `7 dBm` close-range TX power backoff, and `1 ms` anti-phase Interrupt IN reply pacing): dual-device Windows `usbip-win2` Wi-Fi HID gap dropped from `7.47 / 12.63 / 24.86 ms` (`112/s`) to **`1.01 / 3.10 / 11.76 ms` (`638–654/s`, `1.29–1.32 ms` at 75%)** on the wheelbase and **`3.91 / 6.54–6.81 / 16.10–17.72 ms` (`240–247/s`)** on the pedals (`1.42 ms` min / `2.13 ms` median USB/IP TCP RTT).
