# SPDX-License-Identifier: AGPL-3.0-or-later
"""Zero-dependency local HTML5 viewer for native `cmu-sim run --web-port` sessions."""

from __future__ import annotations

import collections
import hashlib
import json
import os
import socket
import tempfile
import threading
import time
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from typing import Optional
from urllib.parse import urlparse

from .input_client import InputBridgeClient
from .usb import DEFAULT_USB_SLOT, UsbManager
from .vnc import VncClient, encode_png

MAX_INPUT_BODY_BYTES = 64 * 1024

INDEX_HTML = """<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8" />
<meta name="viewport" content="width=device-width,initial-scale=1" />
<title>open-connect-sim</title>
<style>
  :root {
    --bg: #fafaf8; --fg: #252525; --fg-muted: #62625e;
    --surface: #f0f0ed; --code-bg: #eeefeb; --border: #d6d6d2;
    --red: #c4162a; --ok: #256a4a;
  }
  @media (prefers-color-scheme: dark) {
    :root {
      --bg: #17181a; --fg: #ededea; --fg-muted: #b2b2ad;
      --surface: #202123; --code-bg: #232426; --border: #353638;
      --red: #e11d36; --ok: #8ec7ac;
    }
  }
  * { box-sizing: border-box; }
  body {
    margin: 0; background: var(--bg); color: var(--fg);
    font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", Helvetica, Arial, sans-serif;
    font-size: 14px; line-height: 1.5;
  }
  .bar {
    border-bottom: 1px solid var(--border);
    padding: 10px 20px; display: flex; justify-content: space-between; align-items: center;
    max-width: 1120px; margin: 0 auto;
  }
  .brand { font-weight: 600; font-size: 15px; letter-spacing: -0.02em; }
  .status { display: flex; gap: 14px; font-size: 13px; color: var(--fg-muted); align-items: center; font-variant-numeric: tabular-nums; }
  .dot { width: 8px; height: 8px; border-radius: 50%; background: var(--red); display: inline-block; margin-right: 6px; }
  .dot.ok { background: var(--ok); }
  main {
    max-width: 1120px; margin: 20px auto; padding: 0 20px;
    display: flex; flex-wrap: wrap; gap: 24px; align-items: flex-start;
  }
  .display { flex: 1 1 640px; min-width: 0; }
  .screen-wrap {
    position: relative; width: 100%; max-width: 800px; aspect-ratio: 800 / 480;
    background: #0a0a0b; border: 1px solid var(--border); overflow: hidden;
  }
  #screen {
    width: 100%; height: 100%; display: block;
    cursor: crosshair; user-select: none; touch-action: none; -webkit-user-drag: none;
  }
  .controls { width: 248px; flex: 0 0 248px; border-top: 1px solid var(--border); padding-top: 12px; }
  .controls h2 {
    margin: 0 0 10px; font-size: 12px; font-weight: 600;
    text-transform: uppercase; letter-spacing: 0.04em; color: var(--fg-muted);
  }
  .knob-grid { display: grid; grid-template-columns: repeat(3, 1fr); gap: 6px; margin-bottom: 10px; }
  button {
    background: var(--bg); color: var(--fg); border: 1px solid var(--border);
    border-radius: 2px; padding: 8px 6px; font: inherit; font-size: 13px; font-weight: 500;
    cursor: pointer;
  }
  button:hover { background: var(--fg); color: var(--bg); border-color: var(--fg); }
  button.primary { background: var(--red); border-color: var(--red); color: #fff; }
  button.primary:hover { background: var(--fg); border-color: var(--fg); color: var(--bg); }
  .row { display: flex; gap: 6px; margin-bottom: 10px; }
  .row button { flex: 1; padding: 6px 8px; font-size: 12.5px; }
  .usb-box { margin-top: 14px; padding-top: 12px; border-top: 1px solid var(--border); }
  .usb-box label { display: block; font-size: 12px; color: var(--fg-muted); margin-bottom: 4px; }
  select, input[type="text"] {
    width: 100%; background: var(--bg); color: var(--fg); border: 1px solid var(--border);
    border-radius: 2px; padding: 6px 8px; font: inherit; font-size: 12.5px; margin-bottom: 8px;
  }
  .usb-status { font-size: 12px; color: var(--fg-muted); min-height: 18px; word-break: break-word; }
  .hint { font-size: 12.5px; color: var(--fg-muted); }
  code { font-family: ui-monospace, SFMono-Regular, Menlo, monospace; font-size: 0.9em; background: var(--code-bg); padding: 1px 4px; border-radius: 2px; }
  details { max-width: 1080px; margin: 0 auto 24px; padding: 10px 20px; border-top: 1px solid var(--border); }
  summary { cursor: pointer; font-size: 13px; font-weight: 500; color: var(--fg-muted); }
  #console {
    margin: 10px 0 0; padding: 10px; background: var(--code-bg); border: 1px solid var(--border);
    font-family: ui-monospace, SFMono-Regular, Menlo, monospace; font-size: 12px;
    line-height: 1.45; max-height: 220px; overflow-y: auto; white-space: pre-wrap; word-break: break-word;
  }
</style>
</head>
<body>
<header class="bar">
  <span class="brand">open-connect-sim</span>
  <div class="status">
    <span><span class="dot" id="dot"></span><span id="state">Connecting...</span></span>
    <span id="fps">0.0 fps</span>
    <span id="coords">x: — y: —</span>
  </div>
</header>
<main>
  <div class="display">
    <div class="screen-wrap">
      <img id="screen" width="800" height="480" alt="CMU Display" />
    </div>
  </div>
  <aside class="controls">
    <h2>Commander Knob</h2>
    <div class="knob-grid">
      <button onclick="sendKey('ccw')" title="Rotate CCW (N)">CCW</button>
      <button onclick="sendKey('up')" title="Tilt Up">Up</button>
      <button onclick="sendKey('cw')" title="Rotate CW (M)">CW</button>
      <button onclick="sendKey('left')" title="Tilt Left">Left</button>
      <button class="primary" onclick="sendKey('enter')" title="Select (Enter)">Select</button>
      <button onclick="sendKey('right')" title="Tilt Right">Right</button>
      <button onclick="sendKey('back')" title="Back (Backspace)">Back</button>
      <button onclick="sendKey('down')" title="Tilt Down">Down</button>
      <button onclick="sendKey('home')" title="Home">Home</button>
    </div>
    <div class="row">
      <button onclick="downloadShot()">Save PNG</button>
      <button onclick="pingBridge()">Ping</button>
    </div>
    <div class="hint">
      Click or drag on the display for touch. Keys: arrows tilt, <code>Enter</code> select,
      <code>Backspace</code> back, <code>M</code> / <code>N</code> rotate.
    </div>
    <div class="hint" id="log" style="margin-top:8px;min-height:18px;"></div>
    <div class="usb-box" id="usbBox" style="display:none;">
      <h2>Virtual USB</h2>
      <label for="usbSlot">Port</label>
      <select id="usbSlot">
        <option value="sda1">USB 1 (/tmp/mnt/sda1)</option>
        <option value="sdb1">USB 2 (/tmp/mnt/sdb1)</option>
      </select>
      <label for="usbSource">USB Drive</label>
      <select id="usbSource"></select>
      <input id="usbCustomPath" type="text" placeholder="/path/to/host/usb/folder" style="display:none;" />
      <div class="row">
        <button class="primary" onclick="insertUsb()">Insert USB</button>
        <button onclick="ejectUsb()">Eject</button>
      </div>
      <div class="usb-status" id="usbStatus">No USB inserted</div>
    </div>
  </aside>
</main>
<details id="consoleDetails">
  <summary>Serial console (UART1)</summary>
  <pre id="console">(open to stream logs...)</pre>
</details>
<script>
const screenEl = document.getElementById('screen');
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
  coordsEl.textContent = `x: ${x} y: ${y}`;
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
  if (ev.target && ['INPUT', 'TEXTAREA', 'SELECT'].includes(ev.target.tagName)) return;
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
const usbBox = document.getElementById('usbBox');
const usbSlotEl = document.getElementById('usbSlot');
const usbSourceEl = document.getElementById('usbSource');
const usbCustomEl = document.getElementById('usbCustomPath');
const usbStatusEl = document.getElementById('usbStatus');
let usbPresets = [];

function syncCustomInput() {
  usbCustomEl.style.display = usbSourceEl.value === '__custom__' ? 'block' : 'none';
}
usbSourceEl.addEventListener('change', syncCustomInput);

function renderUsbState(data) {
  if (!data || !data.available) return;
  usbBox.style.display = 'block';
  const prevVal = usbSourceEl.value;
  usbPresets = data.presets || [];
  usbSourceEl.innerHTML = '';
  for (const p of usbPresets) {
    const opt = document.createElement('option');
    opt.value = p.id;
    opt.textContent = p.label;
    usbSourceEl.appendChild(opt);
  }
  const customOpt = document.createElement('option');
  customOpt.value = '__custom__';
  customOpt.textContent = 'Custom host path...';
  usbSourceEl.appendChild(customOpt);
  if (prevVal && [...usbSourceEl.options].some(o => o.value === prevVal)) {
    usbSourceEl.value = prevVal;
  }
  syncCustomInput();
  const entries = Object.values(data.slots || {});
  if (entries.length === 0) {
    usbStatusEl.textContent = 'No USB inserted';
  } else {
    usbStatusEl.textContent = entries
      .map(s => `${s.slot}: ${s.label} (${s.file_count} files)`)
      .join(' | ');
  }
}

async function refreshUsb() {
  try {
    const r = await fetch('/api/usb', {cache: 'no-store'});
    if (r.ok) renderUsbState(await r.json());
  } catch (_) {}
}

async function insertUsb() {
  const slot = usbSlotEl.value || 'sda1';
  const sel = usbSourceEl.value;
  const body = {action: 'insert', slot};
  if (sel === '__custom__') {
    const p = usbCustomEl.value.trim();
    if (!p) { setLog('Enter a host folder or file path'); return; }
    body.source = p;
  } else {
    const p = usbPresets.find(x => x.id === sel);
    if (p && p.source) body.source = p.source;
    else body.preset = (p && p.preset) || 'empty';
  }
  try {
    const r = await fetch('/api/usb', {
      method: 'POST', headers: {'Content-Type': 'application/json'},
      body: JSON.stringify(body),
    });
    const j = await r.json();
    if (j.ok) {
      setLog(`USB inserted at ${j.slot.guest_path}`);
      renderUsbState(j);
    } else {
      setLog(`usb err: ${j.error}`);
    }
  } catch (e) {
    setLog(`usb err: ${e}`);
  }
}

async function ejectUsb() {
  const slot = usbSlotEl.value || 'sda1';
  try {
    const r = await fetch('/api/usb', {
      method: 'POST', headers: {'Content-Type': 'application/json'},
      body: JSON.stringify({action: 'eject', slot}),
    });
    const j = await r.json();
    if (j.ok) {
      setLog(j.ejected ? `USB ejected (${slot})` : `No USB in ${slot}`);
      renderUsbState(j);
    } else {
      setLog(`usb err: ${j.error}`);
    }
  } catch (e) {
    setLog(`usb err: ${e}`);
  }
}

pollLoop();
pollLogs();
refreshUsb();
setInterval(refreshUsb, 4000);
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
    """Background VNC grabber keeping the latest PNG + ETag ready for 30fps local delivery."""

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


class _NativeCtrlBridge:
    """Minimal line-oriented Unix socket client for native `cmu-hostgl-native --ctrl-sock`."""

    def __init__(self, sock_path: str, timeout: float = 5.0) -> None:
        self.sock_path = sock_path
        self.timeout = timeout

    def _send(self, line: str) -> str:
        s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        s.settimeout(self.timeout)
        try:
            s.connect(self.sock_path)
            s.sendall((line.strip() + "\n").encode("utf-8"))
            return s.recv(4096).decode("utf-8", "replace").strip()
        finally:
            s.close()

    def ping(self) -> bool:
        try:
            return bool(self._send("stats"))
        except Exception:
            return False

    def tap(self, x: int, y: int) -> str:
        return self._send(f"tap {int(x)} {int(y)}")

    def down(self, x: int, y: int) -> str:
        return self._send(f"down {int(x)} {int(y)}")

    def move(self, x: int, y: int) -> str:
        return self._send(f"move {int(x)} {int(y)}")

    def up(self) -> str:
        return self._send("up")

    def key(self, name: str) -> str:
        return self._send(f"key {name}")

    def screenshot(self, path: str) -> str:
        return self._send(f"screenshot {path}")


class NativeFrameCache:
    """Background frame grabber polling `cmu-hostgl-native --ctrl-sock` for PNG frames."""

    def __init__(self, ctrl_sock: str, interval: float = 0.08) -> None:
        self._ctrl = _NativeCtrlBridge(ctrl_sock, timeout=3.0)
        self.interval = interval
        self._lock = threading.Lock()
        self._cond = threading.Condition(self._lock)
        self._png: Optional[bytes] = None
        self._etag: Optional[str] = None
        self._frame_seq: int = 0
        self._stop = threading.Event()
        self._tmp_dir = tempfile.TemporaryDirectory(prefix="cmu-native-view-")
        self._tmp_png = Path(self._tmp_dir.name) / "frame.png"
        self._thread = threading.Thread(target=self._run, daemon=True)

    def start(self) -> None:
        self._thread.start()

    def stop(self) -> None:
        self._stop.set()
        with self._cond:
            self._cond.notify_all()
        try:
            self._tmp_dir.cleanup()
        except Exception:
            pass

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

    def _run(self) -> None:
        while not self._stop.is_set():
            try:
                rc = self._ctrl.screenshot(str(self._tmp_png))
                if rc == "OK" and self._tmp_png.is_file():
                    png = self._tmp_png.read_bytes()
                    etag = f'"{hashlib.sha256(png).hexdigest()[:16]}"'
                    with self._cond:
                        if etag != self._etag or self._png is None:
                            self._png = png
                            self._etag = etag
                            self._frame_seq += 1
                            self._cond.notify_all()
                self._stop.wait(self.interval)
            except Exception:
                self._stop.wait(0.25)


def start_viewer_server(
    vnc_target: Optional[str],
    input_sock: Optional[str],
    host: str = "127.0.0.1",
    port: int = 8080,
    log_buffer: Optional[LogRingBuffer] = None,
    *,
    native_ctrl_sock: Optional[str] = None,
    usb_manager: Optional[UsbManager] = None,
) -> tuple[ThreadingHTTPServer, FrameCache | NativeFrameCache]:
    if native_ctrl_sock:
        cache: FrameCache | NativeFrameCache = NativeFrameCache(native_ctrl_sock)
        bridge: Optional[InputBridgeClient | _NativeCtrlBridge] = _NativeCtrlBridge(native_ctrl_sock)
    else:
        assert vnc_target is not None
        cache = FrameCache(vnc_target)
        bridge = InputBridgeClient(input_sock) if input_sock else None
    bridge_lock = threading.Lock()
    usb_lock = threading.Lock()
    logs = log_buffer or LogRingBuffer()

    class Handler(BaseHTTPRequestHandler):
        def log_message(self, fmt: str, *args) -> None:
            pass

        def _send_json(self, code: int, data: dict) -> None:
            body = json.dumps(data).encode("utf-8")
            self.send_response(code)
            self.send_header("Content-Type", "application/json")
            self.send_header("Cache-Control", "no-store")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def do_GET(self) -> None:
            parsed = urlparse(self.path)
            path = parsed.path
            if path in ("/", "/index.html"):
                body = INDEX_HTML.encode("utf-8")
                self.send_response(HTTPStatus.OK)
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
                    self.end_headers()
                    return
                if etag and inm_clean and inm_clean == etag:
                    self.send_response(HTTPStatus.NOT_MODIFIED)
                    self.send_header("ETag", etag)
                    self.send_header("Cache-Control", "no-store")
                    self.end_headers()
                    return
                self.send_response(HTTPStatus.OK)
                self.send_header("Content-Type", "image/png")
                if etag:
                    self.send_header("ETag", etag)
                self.send_header("Cache-Control", "no-store")
                self.send_header("Content-Length", str(len(png)))
                self.end_headers()
                self.wfile.write(png)
            elif path == "/api/logs":
                self._send_json(200, {"ok": True, "lines": logs.lines()})
            elif path == "/api/usb":
                if usb_manager is None:
                    self._send_json(200, {"ok": True, "available": False, "slots": {}, "presets": []})
                    return
                with usb_lock:
                    slots = {k: v.to_dict() for k, v in usb_manager.status().items()}
                    presets = usb_manager.presets()
                self._send_json(200, {"ok": True, "available": True, "slots": slots, "presets": presets})
            else:
                self.send_response(HTTPStatus.NOT_FOUND)
                self.end_headers()

        def do_POST(self) -> None:
            path = urlparse(self.path).path
            if path == "/api/usb":
                if usb_manager is None:
                    self._send_json(503, {"ok": False, "error": "USB manager unavailable"})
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
                    payload = json.loads(self.rfile.read(length).decode("utf-8"))
                    if not isinstance(payload, dict):
                        self._send_json(400, {"ok": False, "error": "payload must be a JSON object"})
                        return
                    action = str(payload.get("action", "")).strip()
                    slot = str(payload.get("slot") or DEFAULT_USB_SLOT)
                    with usb_lock:
                        if action == "insert":
                            source = payload.get("source")
                            preset = payload.get("preset")
                            label = payload.get("label")
                            if source is not None and not isinstance(source, str):
                                raise ValueError("source must be a string path")
                            if preset is not None and not isinstance(preset, str):
                                raise ValueError("preset must be a string")
                            if label is not None and not isinstance(label, str):
                                raise ValueError("label must be a string")
                            st = usb_manager.insert(
                                source.strip() if isinstance(source, str) and source.strip() else None,
                                slot=slot,
                                preset=preset,
                                label=label,
                            )
                            slots = {k: v.to_dict() for k, v in usb_manager.status().items()}
                            self._send_json(
                                200,
                                {
                                    "ok": True,
                                    "available": True,
                                    "slot": st.to_dict(),
                                    "slots": slots,
                                    "presets": usb_manager.presets(),
                                },
                            )
                        elif action == "eject":
                            if payload.get("all"):
                                ejected_slots = usb_manager.eject_all()
                                ejected = bool(ejected_slots)
                            else:
                                ejected = usb_manager.eject(slot=slot)
                            slots = {k: v.to_dict() for k, v in usb_manager.status().items()}
                            self._send_json(
                                200,
                                {
                                    "ok": True,
                                    "available": True,
                                    "ejected": ejected,
                                    "slots": slots,
                                    "presets": usb_manager.presets(),
                                },
                            )
                        else:
                            self._send_json(400, {"ok": False, "error": f"unknown usb action {action!r}"})
                except (FileNotFoundError, ValueError, TypeError, UnicodeDecodeError, json.JSONDecodeError) as exc:
                    self._send_json(400, {"ok": False, "error": str(exc)})
                except Exception as exc:
                    self._send_json(500, {"ok": False, "error": str(exc)})
                return
            if path != "/api/input":
                self.send_response(HTTPStatus.NOT_FOUND)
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
