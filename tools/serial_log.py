#!/usr/bin/env python3
"""Print the board's serial log for N seconds.

    python tools/serial_log.py [--no-reset] [--stamp] [seconds] [port]

By default the board is reset first, so the log starts at boot. That drops
every attached USB/IP client; pass --no-reset to listen to a running board.
--stamp puts this PC's clock time in front of every line, to line the log up
with something else that happened on the PC.

`idf.py monitor` needs an interactive terminal; this does not, so it is what a
script or an agent uses. Needs pyserial, which the ESP-IDF Python environment
has (run `. ~/esp/esp-idf/export.sh` first).
"""
import sys
import time

import serial

args = [a for a in sys.argv[1:] if not a.startswith("--")]
reset = "--no-reset" not in sys.argv[1:]
stamp = "--stamp" in sys.argv[1:]
secs = float(args[0]) if len(args) > 0 else 10
port = args[1] if len(args) > 1 else "/dev/ttyACM0"

# EN (reset) is pulled low only while RTS is asserted and DTR is not; IO0 the
# other way round. The kernel asserts both when the port is opened, which is
# harmless, but dropping DTR before RTS from there resets the chip. So open
# with DTR still asserted and RTS dropped (pyserial applies DTR first), and
# only then drop DTR.
s = serial.Serial()
s.port = port
s.baudrate = 115200
s.timeout = 0.2
s.dtr = True
s.rts = False
s.open()
s.dtr = False
if reset:
    s.rts = True   # EN low: hold the chip in reset
    time.sleep(0.2)
    s.reset_input_buffer()
    s.rts = False  # release reset
end = time.time() + secs
pending = b""
while time.time() < end:
    data = s.read(4096)
    if not data:
        continue
    if not stamp:
        sys.stdout.write(data.decode("utf-8", "replace"))
        sys.stdout.flush()
        continue
    pending += data
    *lines, pending = pending.split(b"\n")
    now = time.time()
    clock = time.strftime("%H:%M:%S", time.localtime(now)) + f".{int(now * 1000) % 1000:03d}"
    for line in lines:
        sys.stdout.write(f"{clock} {line.decode('utf-8', 'replace').rstrip()}\n")
    sys.stdout.flush()
