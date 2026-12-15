// The page at http://mtemp.local/: reads /api every 10 s and the per-minute logs under /log/ every minute,
// and draws them on a canvas. No external scripts, so it works without internet.
#pragma once
static const char GRAPH_HTML[] = R"HTML(<!doctype html>
<html lang="ja"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>鳥かごの温度</title>
<link rel="icon" href="data:,">
<style>
:root{--bg:#fff;--fg:#222;--sub:#777;--grid:#e2e2e2;--band:#e4f3e4;--line:#c27800;--range:#f2dfb8;--cursor:#888}
@media (prefers-color-scheme:dark){:root{--bg:#111;--fg:#eee;--sub:#999;--grid:#2c2c2c;--band:#163016;--line:#ffc533;--range:#4d3d12;--cursor:#aaa}}
body{margin:0;padding:12px 16px;background:var(--bg);color:var(--fg);font:15px system-ui,sans-serif}
#now{font-size:34px;font-weight:600}
.sub{color:var(--sub)}
button{font:inherit;padding:6px 12px;margin:10px 6px 6px 0;border:1px solid var(--sub);background:none;color:var(--fg);border-radius:6px}
button.on{background:var(--fg);color:var(--bg)}
canvas{display:block;width:100%;height:60vh;touch-action:none}
</style></head><body>
<div id="now">--.-- °C</div>
<div id="info" class="sub"></div>
<div id="heat" class="sub"></div>
<div id="ranges"></div>
<div id="zones">快適域 </div>
<button id="clear">最低・最高をリセット</button>
<div id="stats"></div>
<canvas id="c"></canvas>
<div id="tip" class="sub">&nbsp;</div>
<script>
const RANGES = [[3, '3 時間', 30], [12, '12 時間', 120], [48, '48 時間', 360], [168, '7 日', 1440]];  // hours, label, tick minutes
let range = RANGES[1], rows = [], now = null, cursor = null, busy = false, loaded = 0, band = null;
const files = {};  // day file -> text; past days never change, so only today's is fetched again
const pad = n => String(n).padStart(2, '0');
const fname = d => `${d.getFullYear()}${pad(d.getMonth() + 1)}${pad(d.getDate())}.CSV`;
const hhmm = d => `${d.getHours()}:${pad(d.getMinutes())}`;
const mdhm = d => `${d.getMonth() + 1}/${d.getDate()} ${hhmm(d)}`;

for (const r of RANGES) {
  const b = document.createElement('button');
  b.textContent = r[1];
  b.onclick = () => { range = r; loaded = 0; draw(); tick(); };
  document.getElementById('ranges').append(b);
}
const ZONES = [['成鳥', 25, 30], ['雛', 28, 31]];  // starting points; the band is any two numbers
for (const [name, lo, hi] of ZONES) {
  const b = document.createElement('button');
  b.textContent = `${name} ${lo}〜${hi}`;
  b.onclick = () => setBand(lo, hi);
  document.getElementById('zones').append(b);
}
const own = document.createElement('button');
own.textContent = '数字で決める';
own.onclick = () => {
  const m = (prompt('快適域 下限-上限（°C、例 28-31）', band && band.join('-')) || '').match(/^\s*([\d.]+)\s*[-~〜]\s*([\d.]+)\s*$/);
  if (m) setBand(+m[1], +m[2]);
};
document.getElementById('zones').append(own);

async function tick() {
  if (busy) return;
  busy = true;
  try {
    const a = await (await fetch('/api')).json();
    document.getElementById('now').textContent = a.temp === null ? '--.-- °C' : a.temp.toFixed(2) + ' °C';
    document.getElementById('info').textContent = [a.time || '時刻未設定', a.error, a.sd,
      a.min === null ? '' : `起動かリセットから 最低 ${a.min.toFixed(2)} 最高 ${a.max.toFixed(2)}`].filter(Boolean).join('　');
    const h = a.heat;
    band = [h.lo, h.hi];
    document.getElementById('heat').textContent = `保温電球 ${h.off ? '切（' + h.off + '）' : Math.round(h.duty * 100) + ' %'}　` +
      `快適域 ${h.lo}〜${h.hi} °C（保温電球の目標 ${h.sp.toFixed(1)} °C、${h.limit.toFixed(1)} °C で切る）`;
    for (const b of document.querySelectorAll('#zones button')) b.className = b.textContent.endsWith(` ${h.lo}〜${h.hi}`) ? 'on' : '';
    if (a.time) {
      const [d, t] = a.time.split(' '), [y, mo, da] = d.split('-'), [h, mi, s] = t.split(':');
      now = new Date(y, mo - 1, da, h, mi, s);
    }
    if (Date.now() - loaded > 60000) await loadLogs();
  } catch (e) {
    document.getElementById('info').textContent = '読めません: ' + e;
  }
  busy = false;
}

async function loadLogs() {
  if (!now) return;
  loaded = Date.now();
  const start = new Date(now - range[0] * 3600e3), today = fname(now), out = [];
  for (let d = new Date(start.getFullYear(), start.getMonth(), start.getDate()); d <= now; d.setDate(d.getDate() + 1)) {
    const f = fname(d);
    if (!(f in files) || f === today) {
      const r = await fetch('/log/' + f);
      files[f] = r.ok ? await r.text() : '';
    }
    for (const line of files[f].split('\n')) {
      const m = line.match(/^(\d+)-(\d+)-(\d+) (\d+):(\d+),([-\d.]+),([-\d.]+),([-\d.]+)/);
      if (!m) continue;
      const t = new Date(+m[1], m[2] - 1, +m[3], +m[4], +m[5]).getTime();
      if (t >= +start) out.push([t, +m[6], +m[7], +m[8]]);  // time, mean, min, max of that minute
    }
  }
  rows = out;
  draw();
}

function draw() {
  for (const b of document.querySelectorAll('#ranges button')) b.className = b.textContent === range[1] ? 'on' : '';
  const c = document.getElementById('c'), dpr = devicePixelRatio || 1, W = c.clientWidth, H = c.clientHeight;
  c.width = W * dpr; c.height = H * dpr;
  const g = c.getContext('2d'), css = getComputedStyle(document.documentElement), col = k => css.getPropertyValue(k).trim();
  g.scale(dpr, dpr);
  if (!now || !band) return;
  const t1 = +now, t0 = t1 - range[0] * 3600e3;
  let [lo, hi] = band, out = 0;
  for (const r of rows) { lo = Math.min(lo, r[2]); hi = Math.max(hi, r[3]); if (r[1] < band[0] || r[1] > band[1]) out++; }
  lo = Math.floor((lo - 0.5) / 5) * 5; hi = Math.ceil((hi + 0.5) / 5) * 5;
  const L = 34, R = 8, T = 8, B = 22;
  const x = t => L + (t - t0) / (t1 - t0) * (W - L - R), y = v => T + (hi - v) / (hi - lo) * (H - T - B);

  g.fillStyle = col('--band');
  g.fillRect(L, y(band[1]), W - L - R, y(band[0]) - y(band[1]));
  g.font = '12px system-ui'; g.lineWidth = 1; g.strokeStyle = col('--grid'); g.fillStyle = col('--sub');
  const step = hi - lo <= 10 ? 1 : hi - lo <= 30 ? 5 : 10;
  g.textAlign = 'right'; g.textBaseline = 'middle';
  for (let v = lo; v <= hi; v += step) {
    g.beginPath(); g.moveTo(L, y(v)); g.lineTo(W - R, y(v)); g.stroke();
    g.fillText(v, L - 4, y(v));
  }
  g.textAlign = 'center'; g.textBaseline = 'top';
  for (let d = new Date(new Date(t0).setHours(0, 0, 0, 0)); +d <= t1; d = new Date(+d + range[2] * 60000)) {
    if (+d < t0) continue;
    g.beginPath(); g.moveTo(x(+d), T); g.lineTo(x(+d), H - B); g.stroke();
    g.fillText(range[2] >= 1440 ? `${d.getMonth() + 1}/${d.getDate()}` : hhmm(d), x(+d), H - B + 4);
  }

  g.strokeStyle = col('--range');  // min-max of each minute
  g.beginPath();
  for (const r of rows) { g.moveTo(x(r[0]), y(r[2])); g.lineTo(x(r[0]), y(r[3])); }
  g.stroke();
  g.strokeStyle = col('--line'); g.lineWidth = 1.5;  // mean of each minute; a gap of over 3 min breaks the line
  g.beginPath();
  rows.forEach((r, i) => (i && r[0] - rows[i - 1][0] <= 180e3 ? g.lineTo : g.moveTo).call(g, x(r[0]), y(r[1])));
  g.stroke();

  const stats = document.getElementById('stats');
  if (rows.length) {
    stats.textContent = `この範囲: 最低 ${Math.min(...rows.map(r => r[2])).toFixed(1)} °C　最高 ${Math.max(...rows.map(r => r[3])).toFixed(1)} °C　` +
      `${band[0]}〜${band[1]} °C の外 ${out} 分 / 記録 ${rows.length} 分`;
  } else stats.textContent = 'この範囲の記録はありません';

  const tip = document.getElementById('tip');
  if (cursor === null || !rows.length) { tip.innerHTML = '&nbsp;'; return; }
  const t = t0 + (cursor - L) / (W - L - R) * (t1 - t0);
  let k = rows.findIndex(r => r[0] >= t);
  if (k < 0) k = rows.length - 1;
  if (k > 0 && t - rows[k - 1][0] < rows[k][0] - t) k--;
  const r = rows[k];
  g.strokeStyle = col('--cursor'); g.lineWidth = 1;
  g.beginPath(); g.moveTo(x(r[0]), T); g.lineTo(x(r[0]), H - B); g.stroke();
  tip.textContent = `${mdhm(new Date(r[0]))}　平均 ${r[1].toFixed(2)} °C（${r[2].toFixed(2)}〜${r[3].toFixed(2)}）`;
}

const c = document.getElementById('c');
document.getElementById('clear').onclick = async () => {  // the log and the graphs are not touched
  if (!confirm('最低・最高と経過時間をリセットします（記録とグラフは消えません）')) return;
  await fetch('/api/clear', {method: 'POST'});
  tick();
};
async function setBand(lo, hi) {
  if (!confirm(`快適域を ${lo}〜${hi} °C にします。保温電球の目標は ${(lo + hi) / 2} °C、${hi + 3} °C で切ります`)) return;
  const r = await fetch(`/api/heat?lo=${lo}&hi=${hi}`, {method: 'POST'});
  if (!r.ok) alert('変えられません: ' + (await r.json()).error);
  await tick();
  draw();
}
c.onpointermove = c.onpointerdown = e => { cursor = e.offsetX; draw(); };
c.onpointerleave = () => { cursor = null; draw(); };
onresize = draw;
tick();
setInterval(tick, 10000);
</script></body></html>
)HTML";
