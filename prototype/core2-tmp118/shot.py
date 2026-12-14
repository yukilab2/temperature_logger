"""Grab the Core2 screen over serial and save it as PNG.

Usage: python3 shot.py PORT OUTPREFIX WAIT_S ARG...

Opening the port resets the Core2, so everything runs in one session:
print the boot output for WAIT_S seconds, then go through each ARG.
A digit captures that view (0 digital, 1-3 graphs); any other word, such as
AXIS, is sent as a serial command and added to the names of later files.
"""
import sys
import time

import serial
from PIL import Image


def main():
    """Print the boot output, then capture views and send commands in ARG order."""
    port, prefix, wait = sys.argv[1], sys.argv[2], float(sys.argv[3])
    s = serial.Serial()
    s.port, s.baudrate, s.timeout, s.dtr, s.rts = port, 115200, 20, False, False
    s.open()
    end = time.time() + wait
    while time.time() < end:
        line = s.readline().decode(errors="replace").rstrip()
        if line and not line.startswith("log "):
            print(line)
    for arg in sys.argv[4:]:
        if not arg.isdigit():
            s.write(f"{arg}\n".encode())
            prefix += arg.lower() + "-"
            continue
        s.write(f"VIEW{arg}\n".encode())
        time.sleep(2.5)
        shot(s, f"{prefix}{arg}.png")


def shot(s, out):
    """Send SHOT, read 320x240 RGB565 rows and write them to OUT as PNG."""
    s.reset_input_buffer()
    s.write(b"SHOT\n")
    buf = b""
    while b"SHOT 320 240\n" not in buf:
        chunk = s.read(1)
        if not chunk:
            sys.exit("no SHOT header")
        buf = (buf + chunk)[-64:]
    raw = s.read(320 * 240 * 2)
    if len(raw) != 320 * 240 * 2:
        sys.exit(f"short read {len(raw)}")
    best = None
    for order in ("big", "little"):
        px = [int.from_bytes(raw[i:i + 2], order) for i in range(0, len(raw), 2)]
        hits = sum(1 for p in px[:320 * 18] if p == 0x03E0)  # "SD ok" text colour in the header
        if best is None or hits > best[0]:
            best = (hits, order, px)
    img = Image.new("RGB", (320, 240))
    img.putdata([(((p >> 11) & 31) * 255 // 31, ((p >> 5) & 63) * 255 // 63, (p & 31) * 255 // 31) for p in best[2]])
    img.resize((640, 480), Image.NEAREST).save(out)
    print(f"saved {out} byte order {best[1]} (header green pixels {best[0]})")


if __name__ == "__main__":
    main()
