# Latency log

How often input reports reach the PC, direct and through the board. The number that matters for the rig is the gap between consecutive reports while a control is moving.

## Method

- `python3 tools/report_rate.py <name part> [seconds]` on the PC, reading the device's `/dev/input/eventN`. It prints reports per second and the median, 90%, 99%, 99.9% and maximum gap.
- **The control has to be moving** for the whole run. At rest the input layer produces no events. The 99.9% and maximum figures include moments the control was briefly still (a pedal at its end stop, the wheel reversing), so compare medians and 90% values.
- **The tool zeroes the axes' input "fuzz" for the run and restores it.** Linux's default fuzz (255 on the steering axis, 15 on the pedal axes) swallows most reports. Before the tool did this, the 1 ms wheelbase read as 211 reports/s with a 4 ms median gap; that figure was an artifact and is not in the table.
- Setup: PC wired on `192.168.86.0/24`, board on Wi-Fi channel 1 at about -27 dBm, firmware in plain pass-through. Rig as in [../hardware.md](../hardware.md).

## Results

All on 2026-12-05. Gaps are median / 90% / 99% in ms.

| Run | Wheelbase reports/s | Wheelbase gaps | Pedals reports/s | Pedals gaps |
| --- | --- | --- | --- | --- |
| Direct to the PC | 953 | 1.00 / 1.00 / 2.00 | 246 | 4.00 / 4.09 / 6.01 |
| Through the board, Wi-Fi, 10 s | 112 | 7.47 / 12.63 / 24.86 | 99 | 8.42 / 13.86 / 34.92 |
| Through the board, Wi-Fi, 5 s (end of the robustness run) | 152 | 5.29 / 9.72 / 26.98 | 129 | 6.17 / 11.78 / 23.96 |

Ping from the PC to the board:

- Before anything was attached, 20 packets: 2.6 ms minimum, 6.1 ms average, 29 ms maximum.
- While both devices were attached, 300 packets: 3.9 ms minimum, 5.5 ms median, 11.1 ms at 90%, 20.1 ms at 99%.

## What they show

- **The Wi-Fi round trip is most of each gap.** The median gap through the board (5.3 to 7.5 ms) is close to the median ping (5.5 ms). This is one report per round trip, as the design predicts.
- **Signal strength is not the cause**: -27 dBm is as strong as it gets.
- **The pedals deliver a changed value every 4 ms** even plugged straight in, although their endpoint is polled every 2 ms. So 4 ms is the floor for them.
- **The wheelbase reports continuously, not only on change.** With its input device open it completes about 150 transfers a second through the board at rest (the board's 5 s stats line). With the input device closed, Linux does not poll at all.
- A first direct pedal run read 231 reports/s with a 99% gap of 12 ms and a maximum of 42 ms; the pedal sat still at an end stop for part of it. The steadier second run is the one in the table.

## Not measured yet

- **Ethernet (W5500).** Estimates only: a round trip of 0.5 to 1 ms, which would give the wheelbase a report every 1 to 2 ms and the pedals their native 4 ms.
- **Force feedback** (interrupt OUT). It is a single hop from PC to device rather than a round trip. Estimate on Ethernet: 0.3 to 0.5 ms for the hop, plus up to 1 ms on the USB side for the endpoint's 1 ms interval. Needs Windows.

## Changelog

- 2026-12-05: First direct baselines. Wheelbase baseline redone after the tool learned to zero fuzz.
- 2026-12-05: First run through the board over Wi-Fi, with ping alongside.
- 2026-12-05: Added the 5 s check from the end of the robustness run.
