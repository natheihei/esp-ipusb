#!/usr/bin/env python3
"""Measure how often an input device's reports reach this PC.

    python3 tools/report_rate.py <part of device name> [seconds]
    python3 tools/report_rate.py simagic 10
    python3 tools/report_rate.py heusinkveld 10

Keep the wheel or pedal moving for the whole run: Linux only passes on reports
in which something changed, so a device at rest produces nothing.

Linux also smooths joystick axes ("fuzz": 255 counts on the wheelbase's
steering axis, 15 on the pedals), which swallows most reports during slow
movement and made a 1 ms device look like a 4 ms one. The fuzz is set to 0 for
the length of the run and put back afterwards.

It prints the gaps between consecutive reports. Plugged straight into the PC
the gaps sit at the device's polling period (1 ms wheelbase, 2 ms pedals);
through the ESP32 they show what the network adds, and how unevenly. Run it
both ways and compare. This measures rate and jitter, not end-to-end delay.

Standard library only; needs read access to /dev/input/event*, which the
logged-in user has for joystick-like devices.
"""
import fcntl
import glob
import os
import select
import struct
import sys
import time

EVENT = struct.Struct("llHHi")  # struct input_event on 64-bit Linux
EV_SYN = 0

ABSINFO = struct.Struct("6i")   # value, minimum, maximum, fuzz, flat, resolution
ABS_AXES = 0x40


def _ioc(direction, number):
    return (direction << 30) | (ABSINFO.size << 16) | (ord("E") << 8) | number


def get_abs(fd, axis):
    buf = bytearray(ABSINFO.size)
    fcntl.ioctl(fd, _ioc(2, 0x40 + axis), buf)      # EVIOCGABS
    return list(ABSINFO.unpack(buf))


def set_abs(fd, axis, info):
    fcntl.ioctl(fd, _ioc(1, 0xC0 + axis), ABSINFO.pack(*info))  # EVIOCSABS


def clear_fuzz(fd):
    """Sets every axis's fuzz to 0; returns what to hand to restore_fuzz()."""
    saved = {}
    for axis in range(ABS_AXES):
        try:
            info = get_abs(fd, axis)
        except OSError:
            continue
        if info[1] != info[2] and info[3] != 0:
            saved[axis] = info[3]
            info[3] = 0
            set_abs(fd, axis, info)
    return saved


def restore_fuzz(fd, saved):
    for axis, fuzz in saved.items():
        info = get_abs(fd, axis)
        info[3] = fuzz
        set_abs(fd, axis, info)


def find_device(needle):
    for path in sorted(glob.glob("/sys/class/input/event*")):
        try:
            name = open(f"{path}/device/name").read().strip()
        except OSError:
            continue
        if needle.lower() in name.lower():
            return f"/dev/input/{os.path.basename(path)}", name
    sys.exit(f"no input device with '{needle}' in its name")


def percentile(sorted_values, p):
    return sorted_values[min(len(sorted_values) - 1, int(len(sorted_values) * p / 100))]


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    secs = float(sys.argv[2]) if len(sys.argv) > 2 else 10
    node, name = find_device(sys.argv[1])
    fd = os.open(node, os.O_RDWR | os.O_NONBLOCK)
    saved = clear_fuzz(fd)
    print(f"{name} ({node}): keep it moving for {secs:.0f} s ...", flush=True)

    stamps = []
    try:
        end = time.time() + secs
        while time.time() < end:
            if not select.select([fd], [], [], 0.2)[0]:
                continue
            data = os.read(fd, EVENT.size * 256)
            for off in range(0, len(data) - EVENT.size + 1, EVENT.size):
                sec, usec, kind, code, _ = EVENT.unpack_from(data, off)
                if kind == EV_SYN and code == 0:
                    stamps.append(sec * 1_000_000 + usec)
    finally:
        restore_fuzz(fd, saved)

    # Gaps over 50 ms are pauses in the movement, not delivery delays.
    gaps = sorted(b - a for a, b in zip(stamps, stamps[1:]) if b - a < 50_000)
    if len(gaps) < 20:
        sys.exit(f"only {len(stamps)} reports: was it moving?")
    moving = sum(gaps) / 1e6
    print(f"reports: {len(stamps)}  ({len(gaps) / moving:.0f} per second while moving)")
    print("gap between reports, ms:")
    for label, p in (("median", 50), ("90%", 90), ("99%", 99), ("99.9%", 99.9)):
        print(f"  {label:>6}  {percentile(gaps, p) / 1000:.2f}")
    print(f"  {'max':>6}  {gaps[-1] / 1000:.2f}")


if __name__ == "__main__":
    main()
