"""
Heart bracelet website  (school project, NOT a medical device)

Put this file on PythonAnywhere as  /home/uu1nashat/mysite/flask_app.py
and press the green "Reload" button on the Web tab.

  - The ESP32 sends data to      POST /api/data
  - You open the page            https://uu1nashat.pythonanywhere.com
    and type the 4-number code (1111) to see the live heart data.
"""

import os
import re
import sqlite3
import time

from flask import Flask, jsonify, request

app = Flask(__name__)

# ---------------------------------------------------------------
#  Settings
# ---------------------------------------------------------------
# The devices that are allowed. The code is ALWAYS 4 numbers.
ALLOWED_CODES = {"1111"}

# Secret password. It MUST be the same as DEVICE_KEY in main.cpp.
DEVICE_KEY = "k7Q2xM9pTz4Wn8Rb"

KEEP_ROWS = 7200  # readings we remember per device (2 per second = 1 hour)
ONLINE_SECONDS = 8  # no data for 8 s = device shows "offline"
PRUNE_EVERY = 100  # clean old rows only once every 100 uploads (saves time)
_inserts = 0

DB_FILE = os.path.join(os.path.dirname(os.path.abspath(__file__)), "heart.db")
CODE_RE = re.compile(r"^\d{4}$")  # exactly 4 numbers


# ---------------------------------------------------------------
#  Database (a small file, so the data stays when the site reloads)
# ---------------------------------------------------------------
def db():
    con = sqlite3.connect(DB_FILE)
    con.row_factory = sqlite3.Row
    return con


def init_db():
    con = db()
    con.execute(
        """CREATE TABLE IF NOT EXISTS readings (
               id      INTEGER PRIMARY KEY AUTOINCREMENT,
               code    TEXT    NOT NULL,
               ts      REAL    NOT NULL,
               valid   INTEGER NOT NULL,
               bpm     INTEGER NOT NULL,
               hrv     INTEGER NOT NULL,
               ibi     INTEGER NOT NULL,
               quality INTEGER NOT NULL,
               rhythm  INTEGER NOT NULL,
               spo2    INTEGER NOT NULL,
               alert   INTEGER NOT NULL
           )"""
    )
    con.execute("CREATE INDEX IF NOT EXISTS idx_code_ts ON readings(code, ts)")
    con.commit()
    con.close()


init_db()


def to_int(value, low, high, default=0):
    """Turn whatever came in into a whole number between low and high."""
    try:
        n = int(value)
    except (TypeError, ValueError):
        return default
    return max(low, min(high, n))


# ---------------------------------------------------------------
#  The ESP32 sends its data here
# ---------------------------------------------------------------
@app.route("/api/data", methods=["POST"])
def receive():
    if request.headers.get("X-Device-Key", "") != DEVICE_KEY:
        return jsonify(error="wrong key"), 403

    data = request.get_json(silent=True) or {}
    code = str(data.get("id", ""))
    if not CODE_RE.match(code) or code not in ALLOWED_CODES:
        return jsonify(error="unknown code"), 400

    row = (
        code,
        time.time(),
        to_int(data.get("valid"), 0, 1),
        to_int(data.get("bpm"), 0, 250),
        to_int(data.get("hrv"), 0, 2000),
        to_int(data.get("ibi"), 0, 3000),
        to_int(data.get("quality"), 0, 100),
        to_int(data.get("rhythm"), 0, 2),  # 0 unknown, 1 regular, 2 irregular
        to_int(data.get("spo2"), 0, 100),  # 0 = not measured
        to_int(data.get("alert"), 0, 1),
    )

    con = db()
    con.execute(
        "INSERT INTO readings (code, ts, valid, bpm, hrv, ibi, quality, rhythm, spo2, alert)"
        " VALUES (?,?,?,?,?,?,?,?,?,?)",
        row,
    )
    # throw away the oldest readings so the file never gets huge
    global _inserts
    _inserts += 1
    if _inserts % PRUNE_EVERY == 0:
        con.execute(
            "DELETE FROM readings WHERE code = ? AND id NOT IN "
            "(SELECT id FROM readings WHERE code = ? ORDER BY id DESC LIMIT ?)",
            (code, code, KEEP_ROWS),
        )
    con.commit()
    con.close()
    return jsonify(ok=True)


# ---------------------------------------------------------------
#  The page asks for data here
# ---------------------------------------------------------------
@app.route("/api/history/<code>")
def history(code):
    if not CODE_RE.match(code) or code not in ALLOWED_CODES:
        return jsonify(error="unknown code"), 404

    n = to_int(request.args.get("n"), 1, 500, 120)
    con = db()
    rows = con.execute(
        "SELECT ts, valid, bpm, hrv, ibi, quality, rhythm, spo2, alert "
        "FROM readings WHERE code = ? ORDER BY id DESC LIMIT ?",
        (code, n),
    ).fetchall()
    con.close()

    rows = [dict(r) for r in reversed(rows)]  # oldest first
    now = time.time()
    online = bool(rows) and now - rows[-1]["ts"] <= ONLINE_SECONDS
    return jsonify(now=now, online=online, rows=rows)


# ---------------------------------------------------------------
#  Pages
# ---------------------------------------------------------------
PAGE_HOME = """<!doctype html>
<html lang="en"><head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>Heart bracelet</title>
<link href="https://fonts.googleapis.com/css2?family=Sora:wght@400;600;700;800&display=swap" rel="stylesheet">
<style>
  :root { --paper:#FBF3F3; --card:#FFFFFF; --ink:#14213D; --soft:#5B6580; --pulse:#D61F45;
          --ok:#0B7A55; --line:#E9C9CE; --grid:rgba(214,31,69,.10); }
  @media (prefers-color-scheme: dark) {
    :root { --paper:#08131F; --card:#0E1E2E; --ink:#EAF4FF; --soft:#8EA6BD; --pulse:#FF5C7A;
            --ok:#46E0A0; --line:#1E3850; --grid:rgba(90,170,230,.12); }
  }
  * { box-sizing:border-box; }
  body { margin:0; color:var(--ink); font-family:"Sora", system-ui, sans-serif; background-color:var(--paper);
         background-image:linear-gradient(var(--grid) 1px, transparent 1px), linear-gradient(90deg, var(--grid) 1px, transparent 1px);
         background-size:22px 22px; }

  body { min-height:100vh; display:grid; place-items:center; padding:20px; }
  main { width:100%; max-width:420px; background:var(--card); border:1px solid var(--line);
         border-top:6px solid var(--pulse); border-radius:18px; padding:32px 26px;
         box-shadow:0 18px 50px rgba(20,33,61,.14); }
  h1 { font-size:2.1rem; font-weight:800; margin:0 0 10px; }
  p { color:var(--soft); line-height:1.6; margin:0 0 26px; }
  label { display:block; font-weight:600; margin-bottom:8px; }
  input { width:100%; font:inherit; font-size:2.4rem; font-weight:700; letter-spacing:.4em; text-align:center;
          padding:12px 0 12px .4em; border:2px solid var(--line); border-radius:12px; background:var(--paper); color:var(--ink); }
  button { width:100%; margin-top:16px; padding:15px; font:inherit; font-weight:700; border:0; border-radius:40px;
           background:var(--pulse); color:#fff; cursor:pointer; }
  input:focus-visible, button:focus-visible { outline:3px solid var(--ink); outline-offset:2px; }
  #err { color:var(--pulse); min-height:1.4em; margin-top:12px; font-weight:600; }
</style></head>
<body><main>
  <h1>Heart bracelet</h1>
  <p>Type the 4-number code that is shown on the bottom of the bracelet screen.</p>
  <label for="code">Device code</label>
  <input id="code" inputmode="numeric" pattern="[0-9]{4}" maxlength="4" autocomplete="off" autofocus>
  <button id="go">Show heart data</button>
  <div id="err" role="alert"></div>
</main>
<script>
  const code = document.getElementById("code");
  const err = document.getElementById("err");
  function go() {
    if (!/^[0-9]{4}$/.test(code.value)) { err.textContent = "The code is exactly 4 numbers."; return; }
    location.href = "/d/" + code.value;
  }
  document.getElementById("go").onclick = go;
  code.addEventListener("keydown", e => { if (e.key === "Enter") go(); });
</script>
</body></html>"""


PAGE_DEVICE = """<!doctype html>
<html lang="en"><head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>Heart bracelet __CODE__</title>
<link href="https://fonts.googleapis.com/css2?family=Sora:wght@400;600;700;800&display=swap" rel="stylesheet">
<style>
  :root { --paper:#FBF3F3; --card:#FFFFFF; --ink:#14213D; --soft:#5B6580; --pulse:#D61F45;
          --ok:#0B7A55; --line:#E9C9CE; --grid:rgba(214,31,69,.10); }
  @media (prefers-color-scheme: dark) {
    :root { --paper:#08131F; --card:#0E1E2E; --ink:#EAF4FF; --soft:#8EA6BD; --pulse:#FF5C7A;
            --ok:#46E0A0; --line:#1E3850; --grid:rgba(90,170,230,.12); }
  }
  * { box-sizing:border-box; }
  body { margin:0; color:var(--ink); font-family:"Sora", system-ui, sans-serif; background-color:var(--paper);
         background-image:linear-gradient(var(--grid) 1px, transparent 1px), linear-gradient(90deg, var(--grid) 1px, transparent 1px);
         background-size:22px 22px; }

  body { padding:20px 14px; }
  main { max-width:760px; margin:0 auto; }
  header { display:flex; justify-content:space-between; align-items:center; gap:12px; flex-wrap:wrap; }
  header a { color:var(--soft); }
  .status { display:inline-block; padding:4px 12px; border-radius:30px; border:1.5px solid currentColor; font-size:.8rem; font-weight:700; }
  .status.on { color:var(--ok); } .status.off { color:var(--soft); }
  .hero { display:flex; justify-content:center; align-items:baseline; gap:12px; margin:18px 0 10px; padding:28px 12px;
          background:var(--card); border:1px solid var(--line); border-radius:24px; box-shadow:0 14px 40px rgba(20,33,61,.10); }
  #bpm { font-size:clamp(4.5rem, 22vw, 8.5rem); font-weight:800; line-height:1; font-variant-numeric:tabular-nums; }
  #bpm.beat { color:var(--pulse); }
  .unit { font-size:1.3rem; font-weight:700; color:var(--soft); }
  .heart { align-self:center; font-size:3rem; color:var(--line); }
  #bpm.beat ~ .heart { color:var(--pulse); animation:thump var(--beat, 1s) infinite; }
  @keyframes thump { 15% { transform:scale(1.3); } 35% { transform:scale(1); } }
  @media (prefers-reduced-motion: reduce) { #bpm.beat ~ .heart { animation:none; } }
  #banner { min-height:1.6em; text-align:center; font-weight:700; color:var(--pulse); margin-bottom:10px; }
  .grid { display:grid; grid-template-columns:repeat(auto-fit, minmax(140px, 1fr)); gap:10px; }
  .card { background:var(--card); border:1px solid var(--line); border-left:4px solid var(--pulse); border-radius:10px; padding:14px; }
  .card h2 { font-size:.85rem; font-weight:600; color:var(--soft); margin:0 0 6px; }
  .card .v { font-size:1.6rem; font-weight:800; font-variant-numeric:tabular-nums; }
  .card .n { font-size:.75rem; color:var(--soft); margin-top:4px; }
  canvas { width:100%; height:220px; display:block; margin-top:16px; border:1px solid var(--line); border-radius:14px;
           background-color:var(--card);
           background-image:linear-gradient(var(--grid) 1px, transparent 1px), linear-gradient(90deg, var(--grid) 1px, transparent 1px);
           background-size:22px 22px; }
  h3 { margin:24px 0 8px; font-size:1.05rem; }
  .tablewrap { overflow-x:auto; background:var(--card); border:1px solid var(--line); border-radius:14px; }
  table { width:100%; border-collapse:collapse; font-size:.88rem; font-variant-numeric:tabular-nums; }
  th, td { text-align:left; padding:10px 12px; border-bottom:1px solid var(--line); white-space:nowrap; }
  th { color:var(--soft); font-weight:600; }
  tbody tr:nth-child(even) { background:var(--grid); }
  footer { text-align:center; color:var(--soft); font-size:.8rem; margin:22px 0 8px; }
  body.nospo2 .cSpo2 { display:none; }
</style></head>
<body><main>
  <header>
    <div><strong>Device __CODE__</strong> &nbsp; <span id="status" class="status off">waiting...</span></div>
    <a href="/">Use another code</a>
  </header>

  <div class="hero"><span id="bpm">--</span><span class="unit">BPM</span><span class="heart" aria-hidden="true">&#9829;&#65038;</span></div>
  <div id="banner"></div>

  <div class="grid">
    <div class="card"><h2>Heart rhythm</h2><div class="v" id="rhythm">--</div><div class="n">regular or irregular</div></div>
    <div class="card"><h2>HRV</h2><div class="v" id="hrv">--</div><div class="n">how much the beat gap changes</div></div>
    <div class="card"><h2>Beat gap</h2><div class="v" id="ibi">--</div><div class="n">time between two beats</div></div>
    <div class="card cSpo2"><h2>SpO2</h2><div class="v" id="spo2">--</div><div class="n">oxygen in the blood</div></div>
    <div class="card"><h2>Signal quality</h2><div class="v" id="quality">--</div><div class="n">how clean the signal is</div></div>
  </div>

  <canvas id="chart" width="760" height="200" aria-label="Chart of the last minute of heart rates"></canvas>

  <h3>Last readings</h3>
  <div class="tablewrap">
    <table>
      <thead><tr><th>Time</th><th>BPM</th><th>Rhythm</th><th>HRV</th><th>Beat gap</th><th class="cSpo2">SpO2</th><th>Quality</th></tr></thead>
      <tbody id="rows"></tbody>
    </table>
  </div>

  <footer>School project. These numbers are NOT medical measurements.</footer>
</main>

<script>
const CODE = "__CODE__";
const RHYTHM = ["--", "Regular", "Irregular"];
const $ = id => document.getElementById(id);

function fmt(n, unit) { return n > 0 ? n + (unit || "") : "--"; }
function clock(ts) { return new Date(ts * 1000).toLocaleTimeString(); }

function drawChart(rows) {
  const c = $("chart"), g = c.getContext("2d");
  const css = getComputedStyle(document.documentElement);
  const W = c.width, H = c.height, padL = 36, padR = 10, padT = 10, padB = 18;
  g.clearRect(0, 0, W, H);
  g.font = "12px system-ui"; g.fillStyle = css.getPropertyValue("--soft");
  g.strokeStyle = css.getPropertyValue("--line"); g.lineWidth = 1;

  const lo = 40, hi = 160;               // chart goes from 40 to 160 BPM
  const y = v => padT + (hi - v) / (hi - lo) * (H - padT - padB);
  [55, 80, 120].forEach(v => {          // guide lines (55 and 120 are the alert limits)
    g.beginPath(); g.moveTo(padL, y(v)); g.lineTo(W - padR, y(v)); g.stroke();
    g.fillText(v, 4, y(v) + 4);
  });

  const pts = rows.map((r, i) => ({ i, bpm: r.valid ? r.bpm : 0 }));
  const step = (W - padL - padR) / Math.max(rows.length - 1, 1);
  g.strokeStyle = css.getPropertyValue("--pulse"); g.lineWidth = 2.5; g.lineJoin = "round";
  g.beginPath();
  let pen = false;
  pts.forEach(p => {
    if (!p.bpm) { pen = false; return; }  // gap when there is no finger
    const x = padL + p.i * step, yy = y(Math.max(lo, Math.min(hi, p.bpm)));
    if (pen) g.lineTo(x, yy); else g.moveTo(x, yy);
    pen = true;
  });
  g.stroke();
}

async function refresh() {
  try {
    const res = await fetch("/api/history/" + CODE + "?n=120", { cache: "no-store" });
    if (!res.ok) throw new Error("bad code");
    const d = await res.json();
    const rows = d.rows, last = rows[rows.length - 1];

    const st = $("status");
    st.textContent = d.online ? "online" : (last ? "offline" : "no data yet");
    st.className = "status " + (d.online ? "on" : "off");

    document.body.classList.toggle("nospo2", !rows.some(r => r.spo2 > 0));
    if (!last) return;
    const live = d.online && last.valid;
    $("bpm").textContent = live ? last.bpm : "--";
    $("bpm").classList.toggle("beat", live);
    if (live) document.documentElement.style.setProperty("--beat", (60 / last.bpm).toFixed(1) + "s");
    $("banner").textContent = !d.online ? "The bracelet is not sending data."
      : !last.valid ? "Please put your finger on the sensor and hold still."
      : last.alert ? (last.bpm < 55 ? "Heart rate is LOW" : "Heart rate is HIGH")
      : (last.spo2 > 0 && last.spo2 < 90) ? "SpO2 is LOW" : "";

    $("rhythm").textContent = live ? RHYTHM[last.rhythm] : "--";
    $("hrv").textContent = live ? fmt(last.hrv, " ms") : "--";
    $("ibi").textContent = live ? fmt(last.ibi, " ms") : "--";
    $("spo2").textContent = d.online && last.spo2 > 0 ? last.spo2 + " %" : "--";
    $("quality").textContent = last.valid ? last.quality + " %" : "--";

    $("rows").innerHTML = rows.slice(-20).reverse().map(r =>
      "<tr><td>" + clock(r.ts) + "</td><td>" + (r.valid ? r.bpm : "--") + "</td><td>" +
      (r.valid ? RHYTHM[r.rhythm] : "--") + "</td><td>" + (r.valid ? fmt(r.hrv, " ms") : "--") + "</td><td>" +
      (r.valid ? fmt(r.ibi, " ms") : "--") + "</td><td class='cSpo2'>" + (r.spo2 > 0 ? r.spo2 + " %" : "--") + "</td><td>" +
      (r.valid ? r.quality + " %" : "--") + "</td></tr>").join("");

    drawChart(rows);
  } catch (e) {
    $("status").textContent = "cannot reach the website";
    $("status").className = "status off";
  }
  setTimeout(refresh, 500);   // ask again half a second after the last answer arrived
}

refresh();
</script>
</body></html>"""


@app.route("/")
def home():
    return PAGE_HOME


@app.route("/d/<code>")
def device_page(code):
    if not CODE_RE.match(code) or code not in ALLOWED_CODES:
        return PAGE_HOME, 404
    return PAGE_DEVICE.replace("__CODE__", code)


if __name__ == "__main__":
    app.run(debug=True)
