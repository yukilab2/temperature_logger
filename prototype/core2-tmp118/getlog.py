"""Copy the Core2's microSD log files to a folder on the PC over serial.

Usage: python3 getlog.py PORT OUTDIR

Opening the port restarts the Core2, which loses the minute in progress.
A file that already exists in OUTDIR with the same size is not fetched again,
so only new days and today's growing file are sent.
"""
import pathlib
import sys
import time

import serial


def main():
    """List the log files with LS and fetch the new or changed ones with GET."""
    port, outdir = sys.argv[1], pathlib.Path(sys.argv[2])
    outdir.mkdir(parents=True, exist_ok=True)
    s = serial.Serial()
    s.port, s.baudrate, s.timeout, s.dtr, s.rts = port, 115200, 30, False, False
    s.open()
    time.sleep(5)  # boot, mount the card and refill the graphs before the first command
    s.reset_input_buffer()
    s.write(b"LS\n")
    files = []
    deadline = time.time() + 30
    while (line := readline(s, deadline)) != "LS END":
        if line.startswith("LS "):
            name, size = line[3:].rsplit(" ", 1)
            files.append((name, int(size)))
    if not files:
        sys.exit("no log files (no card, or no /LOG folder)")
    for name, size in files:
        out = outdir / name
        if out.exists() and out.stat().st_size == size:
            print(f"{name} {size} bytes, already here")
            continue
        s.write(f"GET {name}\n".encode())
        deadline = time.time() + 30
        while not (line := readline(s, deadline)).startswith(f"GET {name} "):
            pass
        n = line.rsplit(" ", 1)[1]
        if n == "missing":
            sys.exit(f"{name}: the Core2 could not open it")
        data = s.read(int(n))
        if len(data) != int(n):
            sys.exit(f"{name}: got {len(data)} of {n} bytes")
        out.write_bytes(data)
        print(f"{name} {n} bytes, saved to {out}")


def readline(s, deadline):
    """Return the next line without its line end.

    Exit when nothing arrives, or when the answer has not come by DEADLINE
    (time.time()): the per-second readings keep the line busy, so silence alone
    would never show that the command was lost.
    """
    raw = s.readline()
    if not raw or time.time() > deadline:
        sys.exit("no answer from the Core2 (is the new firmware flashed?)")
    return raw.decode(errors="replace").rstrip()


if __name__ == "__main__":
    main()
