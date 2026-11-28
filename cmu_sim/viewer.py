# SPDX-License-Identifier: AGPL-3.0-or-later
"""Zero-dependency built-in HTML5 interactive viewer for open-connect-sim.

Serves a dark automotive-cockpit web UI showing the live 800x480 Mazda Connect
display with:
  - Direct mouse/touch click & drag mapped to 800x480 touchscreen coordinates (with visual ripple)
  - On-screen Mazda Commander Knob (Rotate CCW/CW, Tilt U/D/L/R, Select, Back, Home)
  - Keyboard shortcuts (Arrow keys, Enter, Backspace, M/N for knob rotate)
  - Efficient ETag / 304 Not Modified live frame updates + one-click PNG download
  - Live HMI/UART console log drawer (/api/logs)
  - CORS + Private Network Access headers so GitHub Pages can connect to a local cmu-sim
"""

from __future__ import annotations

import collections
import hashlib
import json
import threading
import time
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from typing import Optional
from urllib.parse import urlparse

from .input_client import InputBridgeClient
from .vnc import VncClient, encode_png

MAX_INPUT_BODY_BYTES = 64 * 1024

INDEX_HTML = """<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8" />
<meta name="viewport" content="width=device-width,initial-scale=1" />
<title>open-connect-sim — Mazda Connect CMU Simulator</title>
<style>
  :root {
    --bg: #0b0e14; --panel: #141923; --border: #252f42;
    --text: #e6ecf5; --muted: #8b97ab; --accent: #ef4444; --blue: #3b82f6; --ok: #22c55e;
  }
  * { box-sizing: border-box; }
  body {
    margin: 0; padding: 18px; background: var(--bg); color: var(--text);
    font-family: system-ui, -apple-system, Segoe UI, Roboto, sans-serif;
    display: flex; flex-direction: column; align-items: center; gap: 14px;
  }
  header {
    width: 100%; max-width: 1120px; display: flex; justify-content: space-between;
    align-items: center; padding: 10px 16px; background: var(--panel);
    border: 1px solid var(--border); border-radius: 10px; flex-wrap: wrap; gap: 10px;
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
    position: relative; background: #050608; padding: 14px; border-radius: 14px;
    border: 2px solid #262e3d; box-shadow: 0 18px 50px rgba(0,0,0,0.65);
  }
  .screen-wrap { position: relative; width: 800px; max-width: 100%; aspect-ratio: 800 / 480; overflow: hidden; border-radius: 4px; }
  #screen {
    width: 100%; height: 100%; display: block; background: #000;
    cursor: crosshair; user-select: none; touch-action: none; -webkit-user-drag: none;
  }
  .ripple {
    position: absolute; width: 28px; height: 28px; margin: -14px 0 0 -14px;
    border: 2px solid #f87171; border-radius: 50%; pointer-events: none;
    animation: ripple-out 0.45s ease-out forwards;
  }
  @keyframes ripple-out {
    from { transform: scale(0.4); opacity: 0.95; }
    to { transform: scale(2.0); opacity: 0; }
  }
  .controls {
    width: 266px; background: var(--panel); border: 1px solid var(--border);
    border-radius: 12px; padding: 16px; display: flex; flex-direction: column; gap: 12px;
  }
  .controls h2 { margin: 0; font-size: 12px; text-transform: uppercase; letter-spacing: 0.9px; color: var(--muted); }
  .knob-grid { display: grid; grid-template-columns: repeat(3, 1fr); gap: 8px; }
  button {
    background: #1e2636; color: var(--text); border: 1px solid #324058;
    border-radius: 8px; padding: 10px 6px; font-size: 13px; font-weight: 500;
    cursor: pointer; transition: background 0.1s, transform 0.05s;
  }
  button:hover { background: #29354a; }
  button:active { transform: scale(0.96); background: var(--blue); border-color: var(--blue); }
  button.primary { background: #b91c1c; border-color: #ef4444; }
  button.primary:hover { background: #dc2626; }
  .row { display: flex; gap: 8px; }
  .row button { flex: 1; }
  .hint { font-size: 12px; color: var(--muted); line-height: 1.5; }
  code { background: #0b0e14; padding: 1px 5px; border-radius: 4px; color: #cbd5e1; }
  #coords { font-variant-numeric: tabular-nums; }
  details.console-box {
    width: 100%; max-width: 1120px; background: var(--panel);
    border: 1px solid var(--border); border-radius: 10px; padding: 10px 14px;
  }
  details.console-box summary {
    cursor: pointer; font-size: 13px; font-weight: 600; color: var(--muted); user-select: none;
  }
  #console {
    margin: 10px 0 0; padding: 10px; background: #07090e; border-radius: 6px;
    border: 1px solid #1e2636; font-family: ui-monospace, SFMono-Regular, Menlo, monospace;
    font-size: 11.5px; line-height: 1.45; color: #94a3b8;
    max-height: 220px; overflow-y: auto; white-space: pre-wrap; word-break: break-all;
  }
</style>
</head>
<body>
<header>
  <h1>open-connect-sim — Mazda Connect CMU (800×480)</h1>
  <div class="status">
    <span><span class="dot" id="dot"></span><span id="state">Connecting...</span></span>
    <span id="fps">0.0 upd/s</span>
    <span id="coords">x:— y:—</span>
  </div>
</header>
<main>
  <div class="bezel">
    <div class="screen-wrap" id="screenWrap">
      <img id="screen" width="800" height="480" alt="CMU Display" />
    </div>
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
<details class="console-box" id="consoleDetails">
  <summary>Live Guest HMI / UART Console</summary>
  <pre id="console">(open to stream live UART/HMI logs...)</pre>
</details>
<script>
const screenEl = document.getElementById('screen');
const wrapEl = document.getElementById('screenWrap');
const dotEl = document.getElementById('dot');
const stateEl = document.getElementById('state');
const fpsEl = document.getElementById('fps');
const coordsEl = document.getElementById('coords');
const logEl = document.getElementById('log');
const consoleEl = document.getElementById('console');
const consoleDetails = document.getElementById('consoleDetails');

let updates = 0, lastFpsTs = performance.now(), dragging = false, lastMoveTs = 0;
let inputChain = Promise.resolve();

function setLog(msg) { logEl.textContent = msg; }

function showRipple(x, y) {
  const el = document.createElement('div');
  el.className = 'ripple';
  el.style.left = x + 'px';
  el.style.top = y + 'px';
  wrapEl.appendChild(el);
  setTimeout(() => el.remove(), 460);
}

function postInput(body) {
  inputChain = inputChain.then(async () => {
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
  });
  return inputChain;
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
  showRipple(x, y);
  postInput({cmd: 'down', x, y});
});
screenEl.addEventListener('pointermove', ev => {
  const {x, y} = mapCoords(ev);
  if (!dragging) return;
  const now = performance.now();
  if (now - lastMoveTs > 50) {
    lastMoveTs = now;
    postInput({cmd: 'move', x, y});
  }
});
screenEl.addEventListener('pointerup', () => {
  if (!dragging) return;
  dragging = false;
  postInput({cmd: 'up'});
});
screenEl.addEventListener('pointercancel', () => {
  if (dragging) { dragging = false; postInput({cmd: 'up'}); }
});

window.addEventListener('keydown', ev => {
  if (ev.target && ['INPUT', 'TEXTAREA'].includes(ev.target.tagName)) return;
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
let lastEtag = null;
async function pollLoop() {
  while (true) {
    try {
      const headers = lastEtag ? {'If-None-Match': lastEtag} : {};
      const r = await fetch('/api/frame.png?wait=1', {cache: 'no-store', headers});
      if (r.status === 200) {
        lastEtag = r.headers.get('ETag');
        const blob = await r.blob();
        const url = URL.createObjectURL(blob);
        screenEl.src = url;
        if (pendingUrl) URL.revokeObjectURL(pendingUrl);
        pendingUrl = url;
        dotEl.classList.add('ok');
        stateEl.textContent = 'Live';
        updates++;
      } else if (r.status === 304) {
        dotEl.classList.add('ok');
        stateEl.textContent = 'Live';
      } else {
        dotEl.classList.remove('ok');
        stateEl.textContent = 'Waiting for framebuffer...';
        await new Promise(res => setTimeout(res, 250));
        continue;
      }
      const now = performance.now();
      if (now - lastFpsTs >= 1000) {
        fpsEl.textContent = (updates * 1000 / (now - lastFpsTs)).toFixed(1) + ' fps';
        updates = 0; lastFpsTs = now;
      }
    } catch (_) {
      dotEl.classList.remove('ok');
      stateEl.textContent = 'Reconnecting...';
      await new Promise(res => setTimeout(res, 500));
    }
  }
}

async function pollLogs() {
  while (true) {
    if (consoleDetails.open) {
      try {
        const r = await fetch('/api/logs', {cache: 'no-store'});
        if (r.ok) {
          const j = await r.json();
          const atBottom = consoleEl.scrollTop + consoleEl.clientHeight >= consoleEl.scrollHeight - 20;
          consoleEl.textContent = (j.lines || []).join('\n') || '(no logs yet)';
          if (atBottom) consoleEl.scrollTop = consoleEl.scrollHeight;
        }
      } catch (_) {}
    }
    await new Promise(res => setTimeout(res, 800));
  }
}
pollLoop();
pollLogs();
</script>
</body>
</html>
"""


class LogRingBuffer:
    """Thread-safe bounded ring buffer of recent UART/HMI log lines for /api/logs."""

    def __init__(self, maxlen: int = 300) -> None:
        self._buf: collections.deque[str] = collections.deque(maxlen=maxlen)
        self._lock = threading.Lock()

    def append(self, line: str) -> None:
        with self._lock:
            self._buf.append(line)

    def lines(self) -> list[str]:
        with self._lock:
            return list(self._buf)


class FrameCache:
    """Background VNC grabber keeping the latest PNG + ETag ready for real-time 30fps delivery."""

    def __init__(self, vnc_target: str, interval: float = 0.033) -> None:
        self.vnc_target = vnc_target
        self.interval = interval
        self._lock = threading.Lock()
        self._cond = threading.Condition(self._lock)
        self._png: Optional[bytes] = None
        self._etag: Optional[str] = None
        self._frame_seq: int = 0
        self._stop = threading.Event()
        self._thread = threading.Thread(target=self._run, daemon=True)

    def start(self) -> None:
        self._thread.start()

    def stop(self) -> None:
        self._stop.set()
        with self._cond:
            self._cond.notify_all()

    def latest(self) -> tuple[Optional[bytes], Optional[str], int]:
        with self._lock:
            return self._png, self._etag, self._frame_seq

    def wait_next(self, seen_etag: Optional[str], timeout: float = 1.5) -> tuple[Optional[bytes], Optional[str], int]:
        deadline = time.monotonic() + timeout
        with self._cond:
            while not self._stop.is_set():
                if self._png is not None and (seen_etag is None or self._etag != seen_etag):
                    return self._png, self._etag, self._frame_seq
                rem = deadline - time.monotonic()
                if rem <= 0:
                    return self._png, self._etag, self._frame_seq
                self._cond.wait(timeout=rem)
            return self._png, self._etag, self._frame_seq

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
                    png = encode_png(client.width, client.height, rgb, compress_level=1)
                    etag = f'"{hashlib.sha256(rgb).hexdigest()[:16]}"'
                    with self._cond:
                        self._png = png
                        self._etag = etag
                        self._frame_seq += 1
                        self._cond.notify_all()
                    last_rgb = rgb
                self._stop.wait(self.interval)
            except Exception:
                if client is not None:
                    client.close()
                    client = None
                self._stop.wait(0.25)
        if client is not None:
            client.close()


def start_viewer_server(
    vnc_target: str,
    input_sock: Optional[str],
    host: str = "127.0.0.1",
    port: int = 8080,
    log_buffer: Optional[LogRingBuffer] = None,
) -> tuple[ThreadingHTTPServer, FrameCache]:
    cache = FrameCache(vnc_target)
    bridge = InputBridgeClient(input_sock) if input_sock else None
    bridge_lock = threading.Lock()
    logs = log_buffer or LogRingBuffer()
    started_at = time.monotonic()

    class Handler(BaseHTTPRequestHandler):
        def log_message(self, fmt: str, *args) -> None:
            pass

        def _cors_headers(self) -> None:
            self.send_header("Access-Control-Allow-Origin", "*")
            self.send_header("Access-Control-Allow-Methods", "GET, POST, OPTIONS")
            self.send_header("Access-Control-Allow-Headers", "Content-Type, If-None-Match")
            self.send_header("Access-Control-Expose-Headers", "ETag")
            self.send_header("Access-Control-Allow-Private-Network", "true")
            self.send_header("Access-Control-Max-Age", "600")

        def _send_json(self, code: int, data: dict) -> None:
            body = json.dumps(data).encode("utf-8")
            self.send_response(code)
            self._cors_headers()
            self.send_header("Content-Type", "application/json")
            self.send_header("Cache-Control", "no-store")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def do_OPTIONS(self) -> None:
            self.send_response(HTTPStatus.NO_CONTENT)
            self._cors_headers()
            self.end_headers()

        def do_GET(self) -> None:
            parsed = urlparse(self.path)
            path = parsed.path
            if path in ("/", "/index.html"):
                body = INDEX_HTML.encode("utf-8")
                self.send_response(HTTPStatus.OK)
                self._cors_headers()
                self.send_header("Content-Type", "text/html; charset=utf-8")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
            elif path == "/api/frame.png":
                inm = self.headers.get("If-None-Match")
                inm_clean = inm.strip() if inm else None
                if "wait=1" in parsed.query:
                    png, etag, _ = cache.wait_next(inm_clean, timeout=1.5)
                else:
                    png, etag, _ = cache.latest()
                if png is None:
                    self.send_response(HTTPStatus.SERVICE_UNAVAILABLE)
                    self._cors_headers()
                    self.end_headers()
                    return
                if etag and inm_clean and inm_clean == etag:
                    self.send_response(HTTPStatus.NOT_MODIFIED)
                    self._cors_headers()
                    self.send_header("ETag", etag)
                    self.send_header("Cache-Control", "no-store")
                    self.end_headers()
                    return
                self.send_response(HTTPStatus.OK)
                self._cors_headers()
                self.send_header("Content-Type", "image/png")
                if etag:
                    self.send_header("ETag", etag)
                self.send_header("Cache-Control", "no-store")
                self.send_header("Content-Length", str(len(png)))
                self.end_headers()
                self.wfile.write(png)
            elif path == "/api/stream":
                self.send_response(HTTPStatus.OK)
                self._cors_headers()
                self.send_header("Content-Type", "multipart/x-mixed-replace; boundary=frame")
                self.send_header("Cache-Control", "no-store")
                self.end_headers()
                seen_etag: Optional[str] = None
                try:
                    while not cache._stop.is_set():
                        png, etag, _ = cache.wait_next(seen_etag, timeout=2.0)
                        if png is None or etag == seen_etag:
                            continue
                        seen_etag = etag
                        hdr = (
                            f"--frame\r\nContent-Type: image/png\r\n"
                            f"Content-Length: {len(png)}\r\n\r\n"
                        ).encode("ascii")
                        self.wfile.write(hdr)
                        self.wfile.write(png)
                        self.wfile.write(b"\r\n")
                        self.wfile.flush()
                except (BrokenPipeError, ConnectionResetError, OSError):
                    pass
            elif path == "/api/logs":
                self._send_json(200, {"ok": True, "lines": logs.lines()})
            elif path == "/api/status":
                png, etag, seq = cache.latest()
                self._send_json(
                    200,
                    {
                        "ok": True,
                        "uptime_sec": round(time.monotonic() - started_at, 2),
                        "has_frame": png is not None,
                        "frame_seq": seq,
                        "etag": etag,
                        "has_input": bridge is not None,
                    },
                )
            else:
                self.send_response(HTTPStatus.NOT_FOUND)
                self._cors_headers()
                self.end_headers()

        def do_POST(self) -> None:
            path = urlparse(self.path).path
            if path != "/api/input":
                self.send_response(HTTPStatus.NOT_FOUND)
                self._cors_headers()
                self.end_headers()
                return
            if bridge is None:
                self._send_json(503, {"ok": False, "error": "input bridge unavailable"})
                return
            try:
                try:
                    length = int(self.headers.get("Content-Length", "0"))
                except ValueError:
                    self._send_json(400, {"ok": False, "error": "invalid Content-Length"})
                    return
                if length <= 0 or length > MAX_INPUT_BODY_BYTES:
                    self._send_json(413, {"ok": False, "error": "invalid payload size"})
                    return
                try:
                    payload = json.loads(self.rfile.read(length).decode("utf-8"))
                except (UnicodeDecodeError, json.JSONDecodeError) as exc:
                    self._send_json(400, {"ok": False, "error": f"invalid JSON: {exc}"})
                    return
                if not isinstance(payload, dict):
                    self._send_json(400, {"ok": False, "error": "payload must be a JSON object"})
                    return
                cmd = payload.get("cmd", "")
                with bridge_lock:
                    if cmd == "tap":
                        resp = bridge.tap(payload["x"], payload["y"])
                    elif cmd == "down":
                        resp = bridge.down(payload["x"], payload["y"])
                    elif cmd == "move":
                        resp = bridge.move(payload["x"], payload["y"])
                    elif cmd == "up":
                        resp = bridge.up()
                    elif cmd == "key":
                        key_val = payload.get("key")
                        if not isinstance(key_val, str) or not key_val.strip():
                            self._send_json(400, {"ok": False, "error": "missing key"})
                            return
                        resp = bridge.key(key_val)
                    elif cmd == "ping":
                        resp = "PONG" if bridge.ping() else "NO_PONG"
                    else:
                        self._send_json(400, {"ok": False, "error": f"unknown cmd {cmd!r}"})
                        return
                self._send_json(200, {"ok": True, "response": resp})
            except (KeyError, TypeError, ValueError) as exc:
                self._send_json(400, {"ok": False, "error": str(exc)})
            except Exception as exc:
                self._send_json(500, {"ok": False, "error": str(exc)})

    server = ThreadingHTTPServer((host, port), Handler)
    server.daemon_threads = True
    cache.start()
    threading.Thread(target=server.serve_forever, daemon=True).start()
    return server, cache
