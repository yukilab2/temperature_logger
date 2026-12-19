"""Receives the Core2's minute rows into SQLite.

The Core2 POSTs each minute's log row, with its USB power flag appended, to /m/push (or /m/push/<name> when more
than one Core2 sends) with the header X-Key: <MTEMP_PUSH_KEY>. Each row is stored with its arrival time and the name
("" for plain /m/push) in STATE_DIR/mtemp.db, table rows.
GET /m/<MTEMP_VIEW_KEY>/ returns each Core2's latest row and its age as plain text, the unnamed one first.
GET /m/<MTEMP_VIEW_KEY>/graph is a page that draws every Core2's rows; it reads them from rows?h=<hours> as JSON.
Everything else is 404. It listens on 127.0.0.1 only, behind a TLS proxy. Standard library only (Python 3.8).
"""

import hmac
import json
import os
import re
import sqlite3
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qs, urlsplit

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
    def reply(self, code, text, kind="text/plain"):
        data = text.encode()
        self.send_response(code)
        self.send_header("Content-Type", kind + "; charset=utf-8")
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
        url, base = urlsplit(self.path), f"/m/{VIEW_KEY}/"
        sub = url.path[len(base):] if url.path.startswith(base) else None
        if sub == "graph":
            return self.reply(200, PAGE, "text/html")
        if sub == "rows":
            return self.reply(200, json.dumps(rows(parse_qs(url.query).get("h", ["12"])[0])), "application/json")
        if sub != "":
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


def rows(hours):
    """Rows received in the last `hours` (1 to 744), as {dev: [[time, mean, min, max, duty_pct], ...]}, oldest first.

    time is the Core2's "YYYY-MM-DD HH:MM", or the arrival minute while its clock is not set.
    """
    h = min(max(int(hours) if hours.isdigit() else 12, 1), 744)
    since = time.strftime("%Y-%m-%d %H:%M:%S", time.localtime(time.time() - h * 3600))
    out = {}
    with db() as con:  # ponytail: full scan of rows, about 0.5 M a year per Core2; add an index on recv if it gets slow
        for dev, *row in con.execute("SELECT dev, CASE WHEN time LIKE '____-__-__ __:__' THEN time ELSE substr(recv, 1, 16) "
                                     "END, mean, min, max, duty_pct FROM rows WHERE recv >= ? ORDER BY rowid", (since,)):
            out.setdefault(dev, []).append(row)
    return out


# Same drawing as the Core2's own page (src/graph_html.h), without its controls: the band and notes live on the Core2.
PAGE = """<!doctype html>
<html lang="ja"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>鳥かごの温度</title>
<link rel="icon" href="data:,">
<style>
:root{--bg:#fff;--fg:#222;--sub:#777;--grid:#e2e2e2;--line:#c27800;--range:#f2dfb8;--duty:#d0402a}
@media (prefers-color-scheme:dark){:root{--bg:#111;--fg:#eee;--sub:#999;--grid:#2c2c2c;--line:#ffc533;--range:#4d3d12;--duty:#ff7a5c}}
body{margin:0;padding:12px 16px;background:var(--bg);color:var(--fg);font:15px system-ui,sans-serif}
pre{margin:0;font:13px ui-monospace,monospace;white-space:pre-wrap;color:var(--sub)}
h2{font-size:17px;margin:14px 0 4px}
button{font:inherit;padding:6px 12px;margin:10px 6px 6px 0;border:1px solid var(--sub);background:none;color:var(--fg);border-radius:6px}
button.on{background:var(--fg);color:var(--bg)}
canvas{display:block;width:100%;height:40vh}
canvas.d{height:12vh}
</style></head><body>
<pre id="st"></pre>
<div id="ranges"></div>
<div id="devs"></div>
<script>
const RANGES = [[3, '3 時間', 30], [12, '12 時間', 120], [48, '48 時間', 360], [168, '7 日', 1440]];  // hours, label, tick minutes
let range = RANGES[1], data = {};
const pad = n => String(n).padStart(2, '0');
for (const r of RANGES) {
  const b = document.createElement('button');
  b.textContent = r[1];
  b.onclick = () => { range = r; load(); };
  document.getElementById('ranges').append(b);
}

async function load() {
  const st = document.getElementById('st');
  try {
    st.textContent = await (await fetch('./')).text();
    data = await (await fetch('rows?h=' + range[0])).json();
  } catch (e) {
    st.textContent = '読めません: ' + e;
  }
  draw();
}

function canvas(c, H) {  // a 2d context in CSS pixels, its width, and a color reader
  const dpr = devicePixelRatio || 1, W = c.clientWidth;
  c.width = W * dpr; c.height = c.clientHeight * dpr;
  const g = c.getContext('2d'), css = getComputedStyle(document.documentElement);
  g.scale(dpr, dpr);
  g.font = '12px system-ui'; g.lineWidth = 1;
  return [g, W, c.clientHeight, k => css.getPropertyValue(k).trim()];
}

function draw() {
  for (const b of document.querySelectorAll('#ranges button')) b.className = b.textContent === range[1] ? 'on' : '';
  const box = document.getElementById('devs'), t1 = Date.now(), t0 = t1 - range[0] * 3600e3;
  box.replaceChildren();
  for (const [dev, raw] of Object.entries(data)) {
    const rows = raw.filter(r => r[1] !== null).map(r => {
      const [y, mo, d, h, mi] = r[0].split(/[- :]/).map(Number);
      return [new Date(y, mo - 1, d, h, mi).getTime(), r[1], r[2], r[3], r[4]];
    });
    const title = document.createElement('h2'), c = document.createElement('canvas'), dc = document.createElement('canvas');
    title.textContent = dev || 'mtemp';
    dc.className = 'd';
    box.append(title, c, dc);
    const L = 34, R = 8;
    const x = t => L + (t - t0) / (t1 - t0) * (c.clientWidth - L - R);
    let [g, W, H, col] = canvas(c), T = 8, B = 22;
    let lo = Math.min(...rows.map(r => r[2])), hi = Math.max(...rows.map(r => r[3]));
    if (!rows.length) { lo = 20; hi = 30; }
    lo = Math.floor(lo - 0.5); hi = Math.ceil(hi + 0.5);
    const y = v => T + (hi - v) / (hi - lo) * (H - T - B), step = hi - lo <= 10 ? 1 : hi - lo <= 30 ? 5 : 10;
    g.strokeStyle = col('--grid'); g.fillStyle = col('--sub'); g.textAlign = 'right'; g.textBaseline = 'middle';
    for (let v = Math.ceil(lo / step) * step; v <= hi; v += step) {
      g.beginPath(); g.moveTo(L, y(v)); g.lineTo(W - R, y(v)); g.stroke();
      g.fillText(v, L - 4, y(v));
    }
    g.textAlign = 'center'; g.textBaseline = 'top';
    for (let d = new Date(new Date(t0).setHours(0, 0, 0, 0)); +d <= t1; d = new Date(+d + range[2] * 60000)) {
      if (+d < t0) continue;
      g.beginPath(); g.moveTo(x(+d), T); g.lineTo(x(+d), H - B); g.stroke();
      g.fillText(range[2] >= 1440 ? `${d.getMonth() + 1}/${d.getDate()}` : `${d.getHours()}:${pad(d.getMinutes())}`, x(+d), H - B + 4);
    }
    g.strokeStyle = col('--range');  // min-max of each minute
    g.beginPath();
    for (const r of rows) { g.moveTo(x(r[0]), y(r[2])); g.lineTo(x(r[0]), y(r[3])); }
    g.stroke();
    const line = (k, yy, i) => {  // a gap of over 3 min breaks the line
      g.strokeStyle = col(k); g.lineWidth = 1.5; g.beginPath();
      let prev = null;
      for (const r of rows) {
        if (r[i] === null) { prev = null; continue; }
        (prev && r[0] - prev <= 180e3 ? g.lineTo : g.moveTo).call(g, x(r[0]), yy(r[i]));
        prev = r[0];
      }
      g.stroke();
    };
    line('--line', y, 1);
    [g, W, H, col] = canvas(dc); T = 6; B = 6;  // the bulb's duty of each minute
    const yd = v => T + (100 - v) / 100 * (H - T - B);
    g.strokeStyle = col('--grid'); g.fillStyle = col('--sub'); g.textAlign = 'right'; g.textBaseline = 'middle';
    for (const v of [0, 50, 100]) {
      g.beginPath(); g.moveTo(L, yd(v)); g.lineTo(W - R, yd(v)); g.stroke();
      g.fillText(v + '%', L - 4, yd(v));
    }
    line('--duty', yd, 4);
  }
}

load();
setInterval(load, 60000);
addEventListener('resize', draw);
</script></body></html>
"""


if __name__ == "__main__":
    db().close()
    ThreadingHTTPServer(("127.0.0.1", PORT), Handler).serve_forever()
