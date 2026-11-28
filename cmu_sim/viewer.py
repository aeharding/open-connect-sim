# SPDX-License-Identifier: AGPL-3.0-or-later
"""Zero-dependency built-in HTML5 interactive viewer for open-connect-sim.

Serves a dark automotive-cockpit web UI showing the live 800x480 Mazda Connect
display with:
  - Direct mouse/touch click & drag mapped to 800x480 touchscreen coordinates
  - On-screen Mazda Commander Knob (Rotate CCW/CW, Tilt U/D/L/R, Select, Back, Home)
  - Keyboard shortcuts (Arrow keys, Enter, Backspace, M/N for knob rotate)
  - Live frame polling + one-click PNG screenshot download
"""

from __future__ import annotations

import json
import threading
import time
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from typing import Optional
from urllib.parse import urlparse

from .input_client import InputBridgeClient
from .vnc import VncClient, encode_png

INDEX_HTML = """<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8" />
<meta name="viewport" content="width=device-width,initial-scale=1" />
<title>open-connect-sim — Mazda Connect CMU Simulator</title>
<style>
  :root {
    --bg: #0d1016; --panel: #161b24; --border: #273040;
    --text: #e6ecf5; --muted: #8b97ab; --accent: #3b82f6; --ok: #22c55e;
  }
  * { box-sizing: border-box; }
  body {
    margin: 0; padding: 20px; background: var(--bg); color: var(--text);
    font-family: system-ui, -apple-system, Segoe UI, Roboto, sans-serif;
    display: flex; flex-direction: column; align-items: center; gap: 16px;
  }
  header {
    width: 100%; max-width: 1120px; display: flex; justify-content: space-between;
    align-items: center; padding: 10px 16px; background: var(--panel);
    border: 1px solid var(--border); border-radius: 10px;
  }
  header h1 { margin: 0; font-size: 16px; font-weight: 600; letter-spacing: 0.3px; }
  .status { display: flex; gap: 14px; font-size: 13px; color: var(--muted); align-items: center; }
  .dot { width: 9px; height: 9px; border-radius: 50%; background: #ef4444; display: inline-block; margin-right: 6px; }
  .dot.ok { background: var(--ok); }
  main {
    display: flex; flex-wrap: wrap; gap: 18px; justify-content: center;
    align-items: flex-start; width: 100%; max-width: 1120px;
  }
  .bezel {
    background: #050608; padding: 14px; border-radius: 14px;
    border: 2px solid #262e3d; box-shadow: 0 18px 50px rgba(0,0,0,0.65);
  }
  #screen {
    width: 800px; height: 480px; display: block; background: #000;
    border-radius: 4px; cursor: crosshair; user-select: none; -webkit-user-drag: none;
  }
  .controls {
    width: 260px; background: var(--panel); border: 1px solid var(--border);
    border-radius: 12px; padding: 16px; display: flex; flex-direction: column; gap: 14px;
  }
  .controls h2 { margin: 0; font-size: 13px; text-transform: uppercase; letter-spacing: 0.8px; color: var(--muted); }
  .knob-grid {
    display: grid; grid-template-columns: repeat(3, 1fr); gap: 8px;
  }
  button {
    background: #202836; color: var(--text); border: 1px solid #334056;
    border-radius: 8px; padding: 10px 6px; font-size: 13px; font-weight: 500;
    cursor: pointer; transition: background 0.1s, transform 0.05s;
  }
  button:hover { background: #2a3548; }
  button:active { transform: scale(0.96); background: var(--accent); border-color: var(--accent); }
  button.primary { background: #1d4ed8; border-color: #3b82f6; }
  button.primary:hover { background: #2563eb; }
  .row { display: flex; gap: 8px; }
  .row button { flex: 1; }
  .hint { font-size: 12px; color: var(--muted); line-height: 1.5; }
  code { background: #0d1016; padding: 1px 5px; border-radius: 4px; color: #cbd5e1; }
  #coords { font-variant-numeric: tabular-nums; }
</style>
</head>
<body>
<header>
  <h1>open-connect-sim — Mazda Connect CMU (800×480)</h1>
  <div class="status">
    <span><span class="dot" id="dot"></span><span id="state">Connecting...</span></span>
    <span id="fps">0.0 fps</span>
    <span id="coords">x:— y:—</span>
  </div>
</header>
<main>
  <div class="bezel">
    <img id="screen" width="800" height="480" alt="CMU Display" />
  </div>
  <div class="controls">
    <h2>Commander Knob</h2>
    <div class="knob-grid">
      <button onclick="sendKey('ccw')" title="Rotate Counter-Clockwise (N)">↺ CCW</button>
      <button onclick="sendKey('up')" title="Tilt Up (↑)">▲</button>
      <button onclick="sendKey('cw')" title="Rotate Clockwise (M)">CW ↻</button>
      <button onclick="sendKey('left')" title="Tilt Left (←)">◀</button>
      <button class="primary" onclick="sendKey('enter')" title="Press / Select (Enter)">SELECT</button>
      <button onclick="sendKey('right')" title="Tilt Right (→)">▶</button>
      <button onclick="sendKey('back')" title="Back (Backspace)">↩ Back</button>
      <button onclick="sendKey('down')" title="Tilt Down (↓)">▼</button>
      <button onclick="sendKey('home')" title="Home">⌂ Home</button>
    </div>
    <div class="row">
      <button onclick="downloadShot()">📷 Screenshot</button>
      <button onclick="pingBridge()">⚡ Ping</button>
    </div>
    <div class="hint">
      <strong>Touch:</strong> click or drag on the 800×480 screen.<br/>
      <strong>Keys:</strong> <code>Arrows</code> tilt, <code>Enter</code> select,
      <code>Backspace</code> back, <code>M</code>/<code>N</code> rotate CW/CCW.
    </div>
    <div class="hint" id="log" style="color:#93c5fd;min-height:18px;"></div>
  </div>
</main>
<script>
const screenEl = document.getElementById('screen');
const dotEl = document.getElementById('dot');
const stateEl = document.getElementById('state');
const fpsEl = document.getElementById('fps');
const coordsEl = document.getElementById('coords');
const logEl = document.getElementById('log');

let frames = 0, lastFpsTs = performance.now(), dragging = false, lastMoveTs = 0;

function setLog(msg) { logEl.textContent = msg; }

async function postInput(body) {
  try {
    const r = await fetch('/api/input', {
      method: 'POST', headers: {'Content-Type': 'application/json'},
      body: JSON.stringify(body),
    });
    const j = await r.json();
    setLog(j.ok ? `${body.cmd}: ${j.response}` : `err: ${j.error}`);
  } catch (e) {
    setLog(`input err: ${e}`);
  }
}

function sendKey(name) { postInput({cmd: 'key', key: name}); }
function pingBridge() { postInput({cmd: 'ping'}); }
function downloadShot() {
  const a = document.createElement('a');
  a.href = '/api/frame.png?ts=' + Date.now();
  a.download = 'cmu-screenshot-' + Date.now() + '.png';
  a.click();
}

function mapCoords(ev) {
  const r = screenEl.getBoundingClientRect();
  const x = Math.max(0, Math.min(799, Math.round((ev.clientX - r.left) * (800 / r.width))));
  const y = Math.max(0, Math.min(479, Math.round((ev.clientY - r.top) * (480 / r.height))));
  coordsEl.textContent = `x:${x} y:${y}`;
  return {x, y};
}

screenEl.addEventListener('pointerdown', ev => {
  ev.preventDefault();
  dragging = true;
  screenEl.setPointerCapture(ev.pointerId);
  const {x, y} = mapCoords(ev);
  postInput({cmd: 'down', x, y});
});
screenEl.addEventListener('pointermove', ev => {
  const {x, y} = mapCoords(ev);
  if (!dragging) return;
  const now = performance.now();
  if (now - lastMoveTs > 45) {
    lastMoveTs = now;
    postInput({cmd: 'move', x, y});
  }
});
screenEl.addEventListener('pointerup', ev => {
  if (!dragging) return;
  dragging = false;
  postInput({cmd: 'up'});
});
screenEl.addEventListener('pointercancel', () => {
  if (dragging) { dragging = false; postInput({cmd: 'up'}); }
});

window.addEventListener('keydown', ev => {
  const map = {
    ArrowUp: 'up', ArrowDown: 'down', ArrowLeft: 'left', ArrowRight: 'right',
    Enter: 'enter', Backspace: 'back', Escape: 'esc', Home: 'home',
    m: 'cw', M: 'cw', n: 'ccw', N: 'ccw',
  };
  if (map[ev.key]) {
    ev.preventDefault();
    sendKey(map[ev.key]);
  }
});

let pendingUrl = null;
async function pollLoop() {
  while (true) {
    try {
      const r = await fetch('/api/frame.png?ts=' + Date.now(), {cache: 'no-store'});
      if (r.ok) {
        const blob = await r.blob();
        const url = URL.createObjectURL(blob);
        screenEl.src = url;
        if (pendingUrl) URL.revokeObjectURL(pendingUrl);
        pendingUrl = url;
        dotEl.classList.add('ok');
        stateEl.textContent = 'Live';
        frames++;
        const now = performance.now();
        if (now - lastFpsTs >= 1000) {
          fpsEl.textContent = (frames * 1000 / (now - lastFpsTs)).toFixed(1) + ' fps';
          frames = 0; lastFpsTs = now;
        }
        await new Promise(res => setTimeout(res, 120));
      } else {
        dotEl.classList.remove('ok');
        stateEl.textContent = 'Waiting for framebuffer...';
        await new Promise(res => setTimeout(res, 500));
      }
    } catch (_) {
      dotEl.classList.remove('ok');
      stateEl.textContent = 'Reconnecting...';
      await new Promise(res => setTimeout(res, 800));
    }
  }
}
pollLoop();
</script>
</body>
</html>
"""


class FrameCache:
    """Background VNC grabber keeping the latest PNG ready for instant HTTP responses."""

    def __init__(self, vnc_target: str, interval: float = 0.12) -> None:
        self.vnc_target = vnc_target
        self.interval = interval
        self._lock = threading.Lock()
        self._png: Optional[bytes] = None
        self._stop = threading.Event()
        self._thread = threading.Thread(target=self._run, daemon=True)

    def start(self) -> None:
        self._thread.start()

    def stop(self) -> None:
        self._stop.set()

    def latest_png(self) -> Optional[bytes]:
        with self._lock:
            return self._png

    def _run(self) -> None:
        client: Optional[VncClient] = None
        last_rgb: Optional[bytes] = None
        while not self._stop.is_set():
            try:
                if client is None:
                    client = VncClient(self.vnc_target, timeout=3.0)
                    client.connect()
                rgb = client.grab_rgb(incremental=False)
                if rgb != last_rgb or self._png is None:
                    png = encode_png(client.width, client.height, rgb, compress_level=2)
                    with self._lock:
                        self._png = png
                    last_rgb = rgb
                self._stop.wait(self.interval)
            except Exception:
                if client is not None:
                    client.close()
                    client = None
                self._stop.wait(0.5)
        if client is not None:
            client.close()


def start_viewer_server(
    vnc_target: str,
    input_sock: Optional[str],
    host: str = "127.0.0.1",
    port: int = 8080,
) -> tuple[ThreadingHTTPServer, FrameCache]:
    cache = FrameCache(vnc_target)
    cache.start()
    bridge = InputBridgeClient(input_sock) if input_sock else None

    class Handler(BaseHTTPRequestHandler):
        def log_message(self, fmt: str, *args) -> None:
            pass

        def _send_json(self, code: int, data: dict) -> None:
            body = json.dumps(data).encode("utf-8")
            self.send_response(code)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def do_GET(self) -> None:
            path = urlparse(self.path).path
            if path in ("/", "/index.html"):
                body = INDEX_HTML.encode("utf-8")
                self.send_response(HTTPStatus.OK)
                self.send_header("Content-Type", "text/html; charset=utf-8")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
            elif path == "/api/frame.png":
                png = cache.latest_png()
                if png is None:
                    self.send_response(HTTPStatus.SERVICE_UNAVAILABLE)
                    self.end_headers()
                    return
                self.send_response(HTTPStatus.OK)
                self.send_header("Content-Type", "image/png")
                self.send_header("Cache-Control", "no-store")
                self.send_header("Content-Length", str(len(png)))
                self.end_headers()
                self.wfile.write(png)
            else:
                self.send_response(HTTPStatus.NOT_FOUND)
                self.end_headers()

        def do_POST(self) -> None:
            path = urlparse(self.path).path
            if path != "/api/input":
                self.send_response(HTTPStatus.NOT_FOUND)
                self.end_headers()
                return
            if bridge is None:
                self._send_json(503, {"ok": False, "error": "input bridge unavailable"})
                return
            try:
                length = int(self.headers.get("Content-Length", "0"))
                payload = json.loads(self.rfile.read(length).decode("utf-8"))
                cmd = payload.get("cmd", "")
                if cmd == "tap":
                    resp = bridge.tap(payload["x"], payload["y"])
                elif cmd == "down":
                    resp = bridge.down(payload["x"], payload["y"])
                elif cmd == "move":
                    resp = bridge.move(payload["x"], payload["y"])
                elif cmd == "up":
                    resp = bridge.up()
                elif cmd == "key":
                    resp = bridge.key(payload["key"])
                elif cmd == "ping":
                    resp = "PONG" if bridge.ping() else "NO_PONG"
                else:
                    self._send_json(400, {"ok": False, "error": f"unknown cmd {cmd!r}"})
                    return
                self._send_json(200, {"ok": True, "response": resp})
            except Exception as exc:
                self._send_json(500, {"ok": False, "error": str(exc)})

    server = ThreadingHTTPServer((host, port), Handler)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    return server, cache
