// SPDX-License-Identifier: AGPL-3.0-or-later
// Client-side controller for the WebAssembly Mazda Connect CMU simulator.
const kernelInput = document.getElementById('kernelFile');
const initrdInput = document.getElementById('initrdFile');
const kernelNameEl = document.getElementById('kernelName');
const initrdNameEl = document.getElementById('initrdName');
const bootBtn = document.getElementById('bootBtn');
const stopBtn = document.getElementById('stopBtn');
const autoAgreeEl = document.getElementById('autoAgree');
const statusDot = document.getElementById('statusDot');
const statusText = document.getElementById('statusText');
const isolationWarn = document.getElementById('isolationWarn');
const canvas = document.getElementById('screen');
const ctx = canvas.getContext('2d');
const displayEmpty = document.getElementById('displayEmpty');
const fpsEl = document.getElementById('fps');
const coordsEl = document.getElementById('coords');
const inputStatusEl = document.getElementById('inputStatus');
const shotBtn = document.getElementById('shotBtn');
const clearCacheBtn = document.getElementById('clearCacheBtn');
const consoleLogEl = document.getElementById('consoleLog');
const themeToggle = document.getElementById('themeToggle');

// Theme toggle (follows system by default)
const savedTheme = localStorage.getItem('ocs-theme');
if (savedTheme === 'light' || savedTheme === 'dark') {
  document.documentElement.setAttribute('data-theme', savedTheme);
}
themeToggle.addEventListener('click', () => {
  const cur = document.documentElement.getAttribute('data-theme');
  const prefersDark = matchMedia('(prefers-color-scheme: dark)').matches;
  const next = cur ? (cur === 'dark' ? 'light' : 'dark') : (prefersDark ? 'light' : 'dark');
  document.documentElement.setAttribute('data-theme', next);
  localStorage.setItem('ocs-theme', next);
});

// Simple IndexedDB cache so users only pick firmware files once per browser
const DB_NAME = 'open-connect-sim-fw';
const STORE = 'files';

function openDb() {
  return new Promise((resolve, reject) => {
    const req = indexedDB.open(DB_NAME, 1);
    req.onupgradeneeded = () => req.result.createObjectStore(STORE);
    req.onsuccess = () => resolve(req.result);
    req.onerror = () => reject(req.error);
  });
}

async function dbPut(key, value) {
  const db = await openDb();
  return new Promise((resolve, reject) => {
    const tx = db.transaction(STORE, 'readwrite');
    tx.objectStore(STORE).put(value, key);
    tx.oncomplete = () => resolve();
    tx.onerror = () => reject(tx.error);
  });
}

async function dbGet(key) {
  const db = await openDb();
  return new Promise((resolve, reject) => {
    const tx = db.transaction(STORE, 'readonly');
    const req = tx.objectStore(STORE).get(key);
    req.onsuccess = () => resolve(req.result || null);
    req.onerror = () => reject(req.error);
  });
}

async function dbClear() {
  const db = await openDb();
  return new Promise((resolve, reject) => {
    const tx = db.transaction(STORE, 'readwrite');
    tx.objectStore(STORE).clear();
    tx.oncomplete = () => resolve();
    tx.onerror = () => reject(tx.error);
  });
}

function fmtBytes(n) {
  if (n >= 1024 * 1024) return `${(n / (1024 * 1024)).toFixed(1)} MiB`;
  if (n >= 1024) return `${(n / 1024).toFixed(1)} KiB`;
  return `${n} B`;
}

let kernelEntry = null; // { name, buf }
let initrdEntry = null; // { name, buf }
let worker = null;
let inputCtrl = null;
let inputData = null;
let ringMask = 0;
let frames = 0;
let lastFpsTs = performance.now();
let dragging = false;
let lastMoveTs = 0;
const logLines = [];

function setStatus(state, text) {
  statusDot.classList.remove('ok', 'err');
  if (state === 'ok') statusDot.classList.add('ok');
  if (state === 'err') statusDot.classList.add('err');
  statusText.textContent = text;
}

function appendLog(line) {
  logLines.push(line);
  if (logLines.length > 400) logLines.shift();
  const atBottom = consoleLogEl.scrollTop + consoleLogEl.clientHeight >= consoleLogEl.scrollHeight - 24;
  consoleLogEl.textContent = logLines.join('\n');
  if (atBottom) consoleLogEl.scrollTop = consoleLogEl.scrollHeight;
}

function updateButtons() {
  const isoOk = typeof SharedArrayBuffer === 'function' && window.crossOriginIsolated;
  isolationWarn.classList.toggle('hidden', isoOk);
  bootBtn.disabled = !isoOk || Boolean(worker) || !kernelEntry || !initrdEntry;
  stopBtn.disabled = !worker;
  if (!worker && kernelEntry && initrdEntry && isoOk) {
    setStatus('idle', 'Ready to boot');
  }
}

function pushInput(cmd) {
  if (!inputCtrl || !inputData || !worker) {
    inputStatusEl.textContent = 'Boot simulator first';
    return;
  }
  const bytes = new TextEncoder().encode(cmd.trim() + '\n');
  let head = Atomics.load(inputCtrl, 0);
  const tail = Atomics.load(inputCtrl, 1);
  for (let i = 0; i < bytes.length; i++) {
    const next = (head + 1) & ringMask;
    if (next === tail) break;
    inputData[head] = bytes[i];
    head = next;
  }
  Atomics.store(inputCtrl, 0, head);
  inputStatusEl.textContent = cmd.trim();
}

function mapCoords(ev) {
  const r = canvas.getBoundingClientRect();
  const x = Math.max(0, Math.min(799, Math.round((ev.clientX - r.left) * (800 / r.width))));
  const y = Math.max(0, Math.min(479, Math.round((ev.clientY - r.top) * (480 / r.height))));
  coordsEl.textContent = `x: ${x}  y: ${y}`;
  return { x, y };
}

kernelInput.addEventListener('change', async () => {
  const f = kernelInput.files && kernelInput.files[0];
  if (!f) return;
  const buf = await f.arrayBuffer();
  kernelEntry = { name: f.name, buf };
  kernelNameEl.textContent = `${f.name} (${fmtBytes(buf.byteLength)})`;
  try { await dbPut('kernel', kernelEntry); } catch (_) {}
  updateButtons();
});

initrdInput.addEventListener('change', async () => {
  const f = initrdInput.files && initrdInput.files[0];
  if (!f) return;
  const buf = await f.arrayBuffer();
  initrdEntry = { name: f.name, buf };
  initrdNameEl.textContent = `${f.name} (${fmtBytes(buf.byteLength)})`;
  try { await dbPut('initrd', initrdEntry); } catch (_) {}
  updateButtons();
});

clearCacheBtn.addEventListener('click', async () => {
  await dbClear().catch(() => {});
  kernelEntry = null;
  initrdEntry = null;
  kernelInput.value = '';
  initrdInput.value = '';
  kernelNameEl.textContent = 'Not selected';
  initrdNameEl.textContent = 'Not selected';
  setStatus('idle', 'Cached firmware cleared');
  updateButtons();
});

bootBtn.addEventListener('click', () => {
  if (worker || !kernelEntry || !initrdEntry) return;
  logLines.length = 0;
  consoleLogEl.textContent = 'Starting WebAssembly QEMU...\n';

  // 4 KiB lock-free ring buffer: 8-byte header [head, tail] + 4096-byte ring
  const sab = new SharedArrayBuffer(8 + 4096);
  inputCtrl = new Int32Array(sab, 0, 2);
  inputData = new Uint8Array(sab, 8);
  ringMask = inputData.length - 1;

  worker = new Worker('./qemu-worker.js', { type: 'module' });
  worker.onmessage = (ev) => {
    const m = ev.data;
    if (m.type === 'status') {
      setStatus(m.phase === 'running' ? 'ok' : 'idle', m.text);
    } else if (m.type === 'log') {
      appendLog(m.line);
    } else if (m.type === 'frame') {
      const img = new ImageData(new Uint8ClampedArray(m.rgba), m.width, m.height);
      ctx.putImageData(img, 0, 0);
      displayEmpty.classList.add('hidden');
      shotBtn.disabled = false;
      setStatus('ok', 'Running in browser');
      frames++;
      const now = performance.now();
      if (now - lastFpsTs >= 1000) {
        fpsEl.textContent = `${(frames * 1000 / (now - lastFpsTs)).toFixed(1)} fps`;
        frames = 0;
        lastFpsTs = now;
      }
    } else if (m.type === 'error') {
      setStatus('err', `Error: ${m.message}`);
      appendLog(`[error] ${m.message}`);
    }
  };
  worker.onerror = (ev) => {
    setStatus('err', `Worker error: ${ev.message || 'failed'}`);
  };

  // Clone buffers before transfer so local cache stays intact for reboots
  const kCopy = kernelEntry.buf.slice(0);
  const iCopy = initrdEntry.buf.slice(0);
  worker.postMessage(
    {
      type: 'boot',
      kernelBuf: kCopy,
      initrdBuf: iCopy,
      inputSab: sab,
      autoAgree: autoAgreeEl.checked,
      ramMb: 1024,
      cpus: 1,
    },
    [kCopy, iCopy]
  );
  updateButtons();
});

stopBtn.addEventListener('click', () => {
  if (!worker) return;
  worker.terminate();
  worker = null;
  inputCtrl = null;
  inputData = null;
  displayEmpty.classList.remove('hidden');
  shotBtn.disabled = true;
  fpsEl.textContent = '0.0 fps';
  setStatus('idle', 'Stopped');
  updateButtons();
});

document.querySelectorAll('[data-key]').forEach((btn) => {
  btn.addEventListener('click', () => pushInput(`key ${btn.dataset.key}`));
});

shotBtn.addEventListener('click', () => {
  canvas.toBlob((blob) => {
    if (!blob) return;
    const url = URL.createObjectURL(blob);
    const a = document.createElement('a');
    a.href = url;
    a.download = `cmu-browser-${Date.now()}.png`;
    document.body.appendChild(a);
    a.click();
    a.remove();
    setTimeout(() => URL.revokeObjectURL(url), 5000);
  }, 'image/png');
});

canvas.addEventListener('pointerdown', (ev) => {
  if (!worker) return;
  ev.preventDefault();
  dragging = true;
  canvas.setPointerCapture(ev.pointerId);
  const { x, y } = mapCoords(ev);
  pushInput(`down ${x} ${y}`);
});
canvas.addEventListener('pointermove', (ev) => {
  const { x, y } = mapCoords(ev);
  if (!dragging) return;
  const now = performance.now();
  if (now - lastMoveTs > 40) {
    lastMoveTs = now;
    pushInput(`move ${x} ${y}`);
  }
});
canvas.addEventListener('pointerup', () => {
  if (!dragging) return;
  dragging = false;
  pushInput('up');
});
canvas.addEventListener('pointercancel', () => {
  if (dragging) {
    dragging = false;
    pushInput('up');
  }
});

window.addEventListener('keydown', (ev) => {
  if (!worker) return;
  if (ev.target && ['INPUT', 'TEXTAREA'].includes(ev.target.tagName)) return;
  const map = {
    ArrowUp: 'up', ArrowDown: 'down', ArrowLeft: 'left', ArrowRight: 'right',
    Enter: 'enter', Backspace: 'back', Escape: 'esc', Home: 'home',
    m: 'cw', M: 'cw', n: 'ccw', N: 'ccw',
  };
  if (map[ev.key]) {
    ev.preventDefault();
    pushInput(`key ${map[ev.key]}`);
  }
});

// Restore cached firmware from IndexedDB on load
(async () => {
  try {
    const [k, i] = await Promise.all([dbGet('kernel'), dbGet('initrd')]);
    if (k && k.buf) {
      kernelEntry = k;
      kernelNameEl.textContent = `${k.name} (${fmtBytes(k.buf.byteLength)}, cached)`;
    }
    if (i && i.buf) {
      initrdEntry = i;
      initrdNameEl.textContent = `${i.name} (${fmtBytes(i.buf.byteLength)}, cached)`;
    }
  } catch (_) {}
  updateButtons();
})();
