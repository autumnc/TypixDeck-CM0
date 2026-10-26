#!/usr/bin/env python3
"""Send one CDC command to the TypixDeck ESP32 and print the RTC_ reply lines."""
import sys
import time

import serial

cmd = sys.argv[1] if len(sys.argv) > 1 else "RTC_GET"
port = sys.argv[2] if len(sys.argv) > 2 else "/dev/ttyACM0"
wait = float(sys.argv[3]) if len(sys.argv) > 3 else 4.0

s = serial.Serial(port, 115200, timeout=0.5)
s.dtr = True
s.rts = True
time.sleep(0.4)
s.reset_input_buffer()
s.write(cmd.encode() + b"\n")
s.flush()

buf = b""
end = time.time() + wait
while time.time() < end:
    d = s.read(4096)
    if d:
        buf += d
s.close()

text = buf.decode("utf-8", "replace")
hits = [l for l in text.splitlines() if l.startswith("RTC_")]
for line in hits:
    print(line)
if not hits:
    print("(no RTC_ reply) raw tail:")
    for line in text.splitlines()[-8:]:
        print(line)
