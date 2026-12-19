"""Receives the Core2's minute rows into SQLite.

The Core2 POSTs each minute's log row, with its USB power flag appended, to /m/push (or /m/push/<name> when more
than one Core2 sends) with the header X-Key: <MTEMP_PUSH_KEY>. Each row is stored with its arrival time and the name
("" for plain /m/push) in STATE_DIR/mtemp.db, table rows.
GET /m/<MTEMP_VIEW_KEY>/ returns each Core2's latest row and its age as plain text, the unnamed one first; a real page
can come later.
Everything else is 404. It listens on 127.0.0.1 only, behind a TLS proxy. Standard library only (Python 3.8).
"""

import hmac
import os
import re
import sqlite3
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

PUSH_KEY = os.environ["MTEMP_PUSH_KEY"]
VIEW_KEY = os.environ["MTEMP_VIEW_KEY"]
DB = Path(os.environ.get("STATE_DIRECTORY", "/var/lib/mtemp")) / "mtemp.db"
PORT = int(os.environ.get("MTEMP_PORT", "8081"))
# The Core2's log row (see log_minute in main.cpp) plus usb (1 or 0). time is "YYYY-MM-DD HH:MM", or uptime seconds
# while its clock is not set.
COLS = ["time", "mean", "min", "max", "n", "duty_pct", "tmp118", "sht30", "rh_pct", "usb"]
TIME = re.compile(r"\d{4}-\d\d-\d\d \d\d:\d\d|\d{1,10}")
STALE_MIN = 3
PUSH_PATH = re.compile(r"/m/push(?:/([a-z0-9-]{1,16}))?")


def db():
    con = sqlite3.connect(DB)
    con.execute("CREATE TABLE IF NOT EXISTS rows (recv TEXT NOT NULL, " + ", ".join(
        f"{c} {'TEXT' if c == 'time' else 'REAL'}" for c in COLS) + ")")
    if "dev" not in [r[1] for r in con.execute("PRAGMA table_info(rows)")]:  # databases from before names
        con.execute("ALTER TABLE rows ADD COLUMN dev TEXT NOT NULL DEFAULT ''")
    return con


def parse(body):
    """The row's fields as stored values (empty -> None), or None when it is not a Core2 row."""
    f = body.split(",")
    if len(f) != len(COLS) or not TIME.fullmatch(f[0]):
        return None
    try:
        return [f[0]] + [float(v) if v else None for v in f[1:]]
    except ValueError:
        return None


class Handler(BaseHTTPRequestHandler):
    def reply(self, code, text):
        data = text.encode()
        self.send_response(code)
        self.send_header("Content-Type", "text/plain; charset=utf-8")
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(data)

    def do_POST(self):
        size = int(self.headers.get("Content-Length") or 0)
        path = PUSH_PATH.fullmatch(self.path)
        if not path or not hmac.compare_digest(self.headers.get("X-Key", ""), PUSH_KEY) or not 0 < size <= 200:
            return self.reply(404, "not found\n")
        row = parse(self.rfile.read(size).decode("ascii", "replace").strip())
        if row is None:
            return self.reply(400, "bad row\n")
        with db() as con:
            con.execute(f"INSERT INTO rows (recv, dev, {', '.join(COLS)}) VALUES ({','.join('?' * (len(COLS) + 2))})",
                        [time.strftime("%Y-%m-%d %H:%M:%S"), path.group(1) or ""] + row)
        self.reply(200, "ok\n")

    def do_GET(self):
        if self.path != f"/m/{VIEW_KEY}/":
            return self.reply(404, "not found\n")
        with db() as con:
            lasts = con.execute("SELECT dev, recv, time, mean, duty_pct, rh_pct, usb FROM rows "
                                "WHERE rowid IN (SELECT MAX(rowid) FROM rows GROUP BY dev) ORDER BY dev").fetchall()
        if not lasts:
            return self.reply(200, "no data yet\n")
        fmt = lambda v, f: "-" if v is None else format(v, f)  # noqa: E731
        text = ""
        for dev, recv, t, mean, duty, rh, usb in lasts:
            age = (time.time() - time.mktime(time.strptime(recv, "%Y-%m-%d %H:%M:%S"))) / 60
            text += (f"{dev + ': ' if dev else ''}{t}  {fmt(mean, '.2f')} C  RH {fmt(rh, '.1f')} %  bulb {fmt(duty, '.0f')} %  "
                     f"USB {'ok' if usb else 'OFF'}\n"
                     f"received {recv[11:]} ({age:.0f} min ago)" + ("  NO DATA, CHECK THE BOX" if age >= STALE_MIN else "") + "\n")
        self.reply(200, text)

    def log_message(self, fmt, *args):  # no request log: the view key is in the GET path
        pass


if __name__ == "__main__":
    db().close()
    ThreadingHTTPServer(("127.0.0.1", PORT), Handler).serve_forever()
