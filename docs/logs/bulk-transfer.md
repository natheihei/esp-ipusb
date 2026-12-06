# Bulk transfer log

Whether a mass-storage device works through the board, and how fast. This is a correctness check of control and chunked bulk transfers, not a target use: the rig has no bulk devices.

## Method

- A thumb drive on the development hub (see [../hardware.md](../hardware.md)), attached to the PC over Wi-Fi with the stock `usbip` client.
- 2 MiB of random data written to the drive and synced, then read back uncached (`dd iflag=direct`) and compared by SHA-256.

## Results

2026-12-05, firmware in plain pass-through, Wi-Fi:

- The drive is recognised by `usb-storage` and mounts.
- The read-back hash matched on two separate sessions.
- 2 MiB write plus sync: 382 kB/s.
- 2 MiB uncached read: 385 to 421 kB/s.
- A single 4 KiB uncached read takes about 26 ms. It is three URBs (command, data, status), each a network round trip.
- The board logged no warnings or errors during the transfers.

So device list, import, control transfers and chunked bulk transfers work. Throughput is bounded by the round trip per URB, not by full-speed USB.

## Not tested

- A stalled bulk endpoint. Nothing on these drives provokes one, so the halt recovery path (`ClearFeature(ENDPOINT_HALT)`, then data toggle reset) has never run against a real stall.

## Changelog

- 2026-12-05: First mount, write and read-back over Wi-Fi.
