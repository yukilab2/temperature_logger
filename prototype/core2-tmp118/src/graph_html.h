// The page at http://mtemp.local/: reads /api every 10 s and the per-minute logs under /log/ every minute,
// and draws them on a canvas. No external scripts, so it works without internet.
// Under the temperature: the bulb duty, a 5 min mean of the logged per-minute duty. 0 % or 100 % for long means the
// controller has no room left (add or take off cover).
#pragma once
static const char GRAPH_HTML[] = R"HTML(<!doctype html>
<html lang="ja"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>鳥かごの温度</title>
<link rel="icon" href="data:,">
<style>
:root{--bg:#fff;--fg:#222;--sub:#777;--grid:#e2e2e2;--band:#e4f3e4;--line:#c27800;--range:#f2dfb8;--cursor:#888;--duty:#d0402a;--pin:#fbe3dc;--warn:#c0392b;--note:#2b6cb0}
@media (prefers-color-scheme:dark){:root{--bg:#111;--fg:#eee;--sub:#999;--grid:#2c2c2c;--band:#163016;--line:#ffc533;--range:#4d3d12;--cursor:#aaa;--duty:#ff7a5c;--pin:#3d1a12;--warn:#ff8a70;--note:#7ab8ff}}
body{margin:0;padding:12px 16px;background:var(--bg);color:var(--fg);font:15px system-ui,sans-serif}
#now{font-size:34px;font-weight:600}
.sub{color:var(--sub)}
button{font:inherit;padding:6px 12px;margin:10px 6px 6px 0;border:1px solid var(--sub);background:none;color:var(--fg);border-radius:6px}
button.on{background:var(--fg);color:var(--bg)}
canvas{display:block;width:100%;height:60vh;touch-action:pan-y}  /* a vertical flick scrolls the page; a sideways drag moves the cursor */
#d{height:18vh}
#pin{color:var(--warn);font-weight:600}
#notes{max-height:14em;overflow-y:auto;font-variant-numeric:tabular-nums}
#notes div{color:var(--note)}
#notes button{font-size:13px;padding:2px 8px;margin:2px 0 2px 8px}
</style></head><body>
<div id="now">--.-- °C</div>
<div id="info" class="sub"></div>
<div id="heat" class="sub"></div>
<div id="modes">保温電球 </div>
<div id="pin"></div>
<div id="ranges"></div>
<div id="zones">快適域 </div>
<button id="clear">最低・最高をリセット</button>
<button id="note">メモを残す</button> <span id="copied" class="sub"></span>
<div id="stats"></div>
<canvas id="c"></canvas>
<canvas id="d"></canvas>
<div id="tip" class="sub">&nbsp;</div>
<div id="notes"></div>
<script>
const RANGES = [[3, '3 時間', 30], [12, '12 時間', 120], [48, '48 時間', 360], [168, '7 日', 1440]];  // hours, label, tick minutes
let heat = null, range = RANGES[1], rows = [], notes = [], now = null, cursorTime = null, pick = null, cursor = null, busy = false, loaded = 0, band = null;
const files = {};  // day file -> text; past days never change, so only today's is fetched again
const pad = n => String(n).padStart(2, '0');
const fname = d => `${d.getFullYear()}${pad(d.getMonth() + 1)}${pad(d.getDate())}.CSV`;
const hhmm = d => `${d.getHours()}:${pad(d.getMinutes())}`;
const mdhm = d => `${d.getMonth() + 1}/${d.getDate()} ${hhmm(d)}`;
const ymdhm = d => `${d.getFullYear()}/${pad(d.getMonth() + 1)}/${pad(d.getDate())} ${pad(d.getHours())}:${pad(d.getMinutes())}`;
const stamp = d => ymdhm(d).replace(/\//g, '-');  // the form /api/note takes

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
    heat = h;
    for (const b of document.querySelectorAll('#modes button')) b.className = b.dataset.mode === h.mode ? 'on' : '';
    document.getElementById('heat').textContent = (h.mode !== 'auto' ? `保温電球 ${h.off ? '切' : '入'}（${MODES[h.mode]}、積分 ${h.integ.toFixed(2)} で待機）` :
      `保温電球 ${h.off ? '切（' + h.off + '）' : Math.round(h.duty * 100) + ' %'}`) + '　' +
      `快適域 ${h.lo}〜${h.hi} °C（保温電球の目標 ${h.sp.toFixed(1)} °C、${h.limit.toFixed(1)} °C で切る）`;
    const p = h.pinned_min || 0;  // minutes in a row at 95 % or more (+) or 5 % or less (-)
    document.getElementById('pin').textContent = Math.abs(p) < 20 ? '' : p > 0
      ? `保温電球が ${p} 分 100 % のままです。電球だけでは熱が足りません（覆いを足す、部屋を暖める）`
      : `保温電球が ${-p} 分 0 % のままです。電球なしでも暑すぎます（覆いを減らす、面ヒーターを下げる）`;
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
      const m = line.match(/^(\d+)-(\d+)-(\d+) (\d+):(\d+),([-\d.]+),([-\d.]+),([-\d.]+)(?:,\d+,([\d.]+))?/);
      if (!m) continue;
      const t = new Date(+m[1], m[2] - 1, +m[3], +m[4], +m[5]).getTime();
      if (t >= +start) out.push([t, +m[6], +m[7], +m[8], m[9] === undefined ? null : +m[9]]);  // time, mean, min, max, duty % of that minute
    }
  }
  for (let i = 0, j = 0, sum = 0, n = 0; i < out.length; i++) {  // 5 min mean of the duty, ending at each row
    if (out[i][4] !== null) { sum += out[i][4]; n++; }
    for (; out[j][0] <= out[i][0] - 300e3; j++) if (out[j][4] !== null) { sum -= out[j][4]; n--; }
    out[i][5] = n ? sum / n : null;
  }
  rows = out;
  const n = await fetch('/log/NOTES.CSV');  // one file for all days: time,note
  notes = [];
  (n.ok ? await n.text() : '').split('\n').forEach((line, i) => {  // time, text, line number, the line (for edits)
    const m = line.match(/^(\d+)-(\d+)-(\d+) (\d+):(\d+),(.+)$/);
    if (m) notes.push([new Date(+m[1], m[2] - 1, +m[3], +m[4], +m[5]).getTime(), m[6], i, line]);
  });
  notes.sort((a, b) => a[0] - b[0]);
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

  drawDuty(t0, t1, L, R);
  const shown = notes.filter(n => n[0] >= t0 && n[0] <= t1), groups = [];  // hover shows every note near the pointer
  for (let i = 0, j; i < shown.length; i = j) {  // notes less than 14 px apart share one column, at the first one's time
    for (j = i + 1; j < shown.length && x(shown[j][0]) - x(shown[i][0]) < 14; j++);
    groups.push([x(shown[i][0]), shown.slice(i, j)]);
  }
  g.font = '12px system-ui'; g.fillStyle = col('--note'); g.strokeStyle = col('--bg'); g.lineWidth = 3;
  for (const [gx, ns] of groups) {  // the first note written downward from the top at its time
    g.save(); g.translate(gx, T + 2); g.rotate(Math.PI / 2);
    g.textAlign = 'left'; g.textBaseline = 'middle'; g.strokeText(ns[0][1], 0, 0); g.fillText(ns[0][1], 0, 0); g.restore();
    for (const n of ns.slice(1)) {  // no room for the others' text: a small triangle on the time axis marks each
      const nx = x(n[0]), ny = H - B;
      g.beginPath(); g.moveTo(nx, ny - 7); g.lineTo(nx - 4, ny); g.lineTo(nx + 4, ny); g.closePath(); g.fill();
    }
  }
  const list = document.getElementById('notes'), key = shown.map(n => n[3]).join('\n');
  if (list.dataset.key !== key) {  // rebuilt only when the notes change, so the scroll position stays
    list.dataset.key = key;
    list.replaceChildren(...[...shown].reverse().map(n => {  // newest first
      const d = document.createElement('div'), ed = document.createElement('button'), del = document.createElement('button');
      d.textContent = `${ymdhm(new Date(n[0]))}　${n[1]}`;
      ed.textContent = '直す'; del.textContent = '消す';
      ed.onclick = () => editNote(n);
      del.onclick = () => confirm(`このメモを消します: ${hhmm(new Date(n[0]))} ${n[1]}`) && sendEdit(n, 'delete=1');
      d.append(ed, del);
      return d;
    }));
  }
  const stats = document.getElementById('stats');
  if (rows.length) {
    stats.textContent = `この範囲: 最低 ${Math.min(...rows.map(r => r[2])).toFixed(1)} °C　最高 ${Math.max(...rows.map(r => r[3])).toFixed(1)} °C　` +
      `${band[0]}〜${band[1]} °C の外 ${out} 分 / 記録 ${rows.length} 分`;
  } else stats.textContent = 'この範囲の記録はありません';

  const near = cursor === null ? [] : shown.filter(n => Math.abs(x(n[0]) - cursor) <= 10);
  if (near.length) {  // the notes under the pointer, in a box beside it
    const lines = near.map(n => `${hhmm(new Date(n[0]))}　${n[1]}`), w = Math.max(...lines.map(s => g.measureText(s).width)) + 12;
    const bx = cursor + 12 + w <= W - R ? cursor + 12 : Math.max(L, cursor - 12 - w), by = T + 46, h = lines.length * 17 + 8;
    g.fillStyle = col('--bg'); g.strokeStyle = col('--note'); g.lineWidth = 1;
    g.fillRect(bx, by, w, h); g.strokeRect(bx, by, w, h);
    g.fillStyle = col('--note'); g.textAlign = 'left'; g.textBaseline = 'top';
    lines.forEach((s, k) => g.fillText(s, bx + 6, by + 5 + k * 17));
  }
  const tip = document.getElementById('tip');
  cursorTime = null;
  if (cursor === null || !rows.length) { tip.innerHTML = '&nbsp;'; return; }
  const t = t0 + (cursor - L) / (W - L - R) * (t1 - t0);
  let k = rows.findIndex(r => r[0] >= t);
  if (k < 0) k = rows.length - 1;
  if (k > 0 && t - rows[k - 1][0] < rows[k][0] - t) k--;
  const r = rows[k];
  g.strokeStyle = col('--cursor'); g.lineWidth = 1;
  g.beginPath(); g.moveTo(x(r[0]), T); g.lineTo(x(r[0]), H - B); g.stroke();
  cursorTime = r[0];
  const lab = ymdhm(new Date(r[0])), lw = g.measureText(lab).width + 8, lx = Math.min(Math.max(x(r[0]) - lw / 2, L), W - R - lw);
  g.fillStyle = col('--fg'); g.fillRect(lx, H - B + 1, lw, 18);  // the cursor's date and time, over the time axis
  g.fillStyle = col('--bg'); g.textAlign = 'left'; g.textBaseline = 'top'; g.fillText(lab, lx + 4, H - B + 4);
  tip.textContent = `${mdhm(new Date(r[0]))}　平均 ${r[1].toFixed(2)} °C（${r[2].toFixed(2)}〜${r[3].toFixed(2)}）` +
    (r[5] === null ? '' : `　保温電球 ${Math.round(r[5])} %（5 分平均）`);
}

// The bulb duty on the same time axis. Shaded: 0-5 % and 95-100 %, where the controller has no room left.
function drawDuty(t0, t1, L, R) {
  const c = document.getElementById('d'), dpr = devicePixelRatio || 1, W = c.clientWidth, H = c.clientHeight;
  c.width = W * dpr; c.height = H * dpr;
  const g = c.getContext('2d'), css = getComputedStyle(document.documentElement), col = k => css.getPropertyValue(k).trim();
  g.scale(dpr, dpr);
  const T = 6, B = 6, x = t => L + (t - t0) / (t1 - t0) * (W - L - R), y = v => T + (100 - v) / 100 * (H - T - B);
  g.fillStyle = col('--pin');
  g.fillRect(L, y(100), W - L - R, y(95) - y(100));
  g.fillRect(L, y(5), W - L - R, y(0) - y(5));
  g.font = '12px system-ui'; g.lineWidth = 1; g.strokeStyle = col('--grid'); g.fillStyle = col('--sub');
  g.textAlign = 'right'; g.textBaseline = 'middle';
  for (const v of [0, 50, 100]) {
    g.beginPath(); g.moveTo(L, y(v)); g.lineTo(W - R, y(v)); g.stroke();
    g.fillText(v + '%', L - 4, y(v));
  }
  g.strokeStyle = col('--duty'); g.lineWidth = 1.5;
  g.beginPath();
  let prev = null;
  for (const r of rows) {
    if (r[5] === null) { prev = null; continue; }
    (prev && r[0] - prev <= 180e3 ? g.lineTo : g.moveTo).call(g, x(r[0]), y(r[5]));
    prev = r[0];
  }
  g.stroke();
  if (cursor !== null) {
    g.strokeStyle = col('--cursor'); g.lineWidth = 1;
    g.beginPath(); g.moveTo(cursor, T); g.lineTo(cursor, H - B); g.stroke();
  }
}

const c = document.getElementById('c');
// "22:11 covered the box" -> the text, and the time on the day of base; past says a time later than base is the day before
// "[[YYYY/]MM/DD ]HH:MM text" -> the text, and that time; a missing date is base's day, and with past a time later
// than base means the day before. No time in front: the note is for now.
function noteArgs(s, base, past) {
  const m = s.trim().match(/^(?:(?:(\d{4})[\/-])?(\d{1,2})[\/-](\d{1,2})\s+)?(\d{1,2}):(\d{2})\s+(.+)$/);
  let q = 'text=' + encodeURIComponent(m ? m[6] : s.trim());
  if (m) {
    const t = new Date(base);
    if (m[3]) t.setFullYear(m[1] ? +m[1] : t.getFullYear(), m[2] - 1, +m[3]);
    t.setHours(+m[4], +m[5], 0, 0);
    if (past && !m[3] && t > base) t.setDate(t.getDate() - 1);
    q += '&time=' + encodeURIComponent(stamp(t));
  }
  return q;
}
async function sendNote(path, q) {
  const r = await fetch(path + '?' + q, {method: 'POST'});
  if (!r.ok) alert('できません: ' + (await r.json()).error);
  loaded = 0;
  await tick();
}
const sendEdit = (n, q) => sendNote('/api/note/edit', `n=${n[2]}&was=${encodeURIComponent(n[3])}&${q}`);
function editNote(n) {
  const s = prompt('メモを直す（先頭の日時も直せます）', `${ymdhm(new Date(n[0]))} ${n[1]}`);
  if (s && s.trim()) sendEdit(n, noteArgs(s, n[0], false));
}
const noteButton = document.getElementById('note');
noteButton.onclick = () => {  // after a click or tap on the graph, the note starts with that time
  const s = prompt('メモ（例: カバーした）。先頭に 22:11 や 2026/12/16 22:11 と書くと、その日時に付けます。書かなければ今の時刻',
    pick === null ? '' : ymdhm(new Date(pick)) + ' ');
  if (!s || !s.trim() || !now) return;
  pick = null;
  noteButton.textContent = 'メモを残す';
  sendNote('/api/note', noteArgs(s, now, true));
};
const MODES = {auto: '自動', on: '入れっぱなし', off: '切りっぱなし'};
const MODE_ASK = {
  auto: i => `保温電球を自動制御にします。積分 ${i} から始めます`,
  on: () => '保温電球を入れっぱなしにします。快適域の上限 + 3 °C では切ります。積分はそのまま待ちます',
  off: () => '保温電球を切りっぱなしにします。積分はそのまま待ちます',
};
for (const [mode, label] of Object.entries(MODES)) {  // auto, on, off; replaces moving the plug to the wall
  const b = document.createElement('button');
  b.textContent = label; b.dataset.mode = mode;
  b.onclick = async () => {
    if (!heat || heat.mode === mode || !confirm(MODE_ASK[mode](heat.integ.toFixed(2)))) return;
    const r = await fetch(`/api/heat?mode=${mode}`, {method: 'POST'});
    if (!r.ok) alert('変えられません: ' + (await r.json()).error);
    await tick();
  };
  document.getElementById('modes').append(b);
}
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
for (const el of [c, document.getElementById('d')]) {
  el.onpointermove = e => { cursor = e.offsetX; draw(); };
  el.onpointerdown = e => {  // also picks that time for the next note
    cursor = e.offsetX; draw();
    pick = cursorTime;
    noteButton.textContent = pick === null ? 'メモを残す' : `メモを残す（${ymdhm(new Date(pick))}）`;
  };
  el.onpointerleave = () => { cursor = null; draw(); };
  el.onclick = () => pick !== null && copyText(ymdhm(new Date(pick)));
}
// The page is plain http, where navigator.clipboard is missing, so the old copy command is the fallback.
function copyText(s) {
  const done = ok => {
    document.getElementById('copied').textContent = ok ? `${s} をコピーしました` : 'コピーできませんでした';
    setTimeout(() => document.getElementById('copied').textContent = '', 3000);
  };
  if (navigator.clipboard && isSecureContext) return navigator.clipboard.writeText(s).then(() => done(true), () => done(false));
  const ta = document.createElement('textarea');
  ta.value = s; ta.style.cssText = 'position:fixed;top:0;left:0;opacity:0;font-size:16px';  // 16px: no zoom on iPhone
  document.body.append(ta);
  ta.select(); ta.setSelectionRange(0, s.length);
  let ok = false;
  try { ok = document.execCommand('copy'); } catch (e) {}
  ta.remove();
  done(ok);
}
onresize = draw;
tick();
setInterval(tick, 10000);
</script></body></html>
)HTML";
