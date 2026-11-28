// SPDX-License-Identifier: AGPL-3.0-or-later
// Client-side controller for the WebAssembly Mazda Connect CMU simulator.
import { unpackMazdaUp } from './up-unpacker.js';

const upInput = document.getElementById('upFile');
const upStatusEl = document.getElementById('upStatus');
const progressWrap = document.getElementById('progressWrap');
const progressBar = document.getElementById('progressBar');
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

// IndexedDB local cache so users only unpack .up once per browser
const DB_NAME = 'open-connect-sim-fw-v5';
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

let kernelEntry = null; // { name, buf: ArrayBuffer }
let initrdEntry = null; // { name, blob: Blob } (boot initrd or full manual initramfs)
let diskEntry = null;   // { name, blob: Blob } (optional ext2 rootfs SD image)
let unpacking = false;
let worker = null;
let glCanvasEl = null;
let glActive = false;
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

function setProgress(pct) {
  if (pct === null) {
    progressWrap.classList.add('hidden');
    progressBar.style.width = '0%';
  } else {
    progressWrap.classList.remove('hidden');
    progressBar.style.width = `${Math.max(0, Math.min(100, pct))}%`;
  }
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
  bootBtn.disabled = !isoOk || unpacking || Boolean(worker) || !kernelEntry || !initrdEntry;
  stopBtn.disabled = !worker;
  upInput.disabled = unpacking || Boolean(worker);
  if (!worker && !unpacking && kernelEntry && initrdEntry && isoOk) {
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

async function handleUpFile(file) {
  if (!file || unpacking || worker) return;
  unpacking = true;
  updateButtons();
  setProgress(2);
  setStatus('idle', 'Unpacking .up firmware...');
  upStatusEl.textContent = `${file.name} (${fmtBytes(file.size)})`;

  try {
    const res = await unpackMazdaUp(file, {
      onProgress: (pct, text) => {
        setProgress(pct);
        setStatus('idle', text);
      },
    });
    kernelEntry = { name: `${file.name} (kernel)`, buf: res.kernelBuf };
    initrdEntry = { name: `${file.name} (rootfs)`, blob: res.initrdBlob };
    diskEntry = null;
    upStatusEl.textContent = `${file.name} — ready (${fmtBytes(res.initrdBlob.size)} rootfs, WebGL2 HostGL)`;
    kernelNameEl.textContent = `Extracted from ${file.name} (${fmtBytes(res.kernelBuf.byteLength)})`;
    initrdNameEl.textContent = `Extracted from ${file.name} (${fmtBytes(res.initrdBlob.size)})`;
    try {
      await Promise.all([
        dbPut('kernel', kernelEntry),
        dbPut('initrd', initrdEntry),
        dbPut('disk', null),
        dbPut('upName', file.name),
      ]);
    } catch (_) {}
    setProgress(null);
    setStatus('ok', 'Firmware unpacked — ready to boot');
  } catch (err) {
    setProgress(null);
    const msg = err && err.message ? err.message : String(err);
    setStatus('err', msg);
    upStatusEl.textContent = `Failed: ${msg}`;
  } finally {
    unpacking = false;
    updateButtons();
  }
}

upInput.addEventListener('change', () => {
  const f = upInput.files && upInput.files[0];
  if (f) handleUpFile(f);
});

// Support drag-and-drop of a .up file directly onto the display area
const displayFrame = document.getElementById('displayFrame');
displayFrame.addEventListener('dragover', (ev) => {
  ev.preventDefault();
  displayFrame.classList.add('dragover');
});
displayFrame.addEventListener('dragleave', () => displayFrame.classList.remove('dragover'));
displayFrame.addEventListener('drop', (ev) => {
  ev.preventDefault();
  displayFrame.classList.remove('dragover');
  const f = ev.dataTransfer && ev.dataTransfer.files && ev.dataTransfer.files[0];
  if (f && f.name.toLowerCase().endsWith('.up')) {
    handleUpFile(f);
  }
});

// Advanced manual inputs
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
  const blob = new Blob([await f.arrayBuffer()], { type: 'application/octet-stream' });
  initrdEntry = { name: f.name, blob };
  diskEntry = null;
  initrdNameEl.textContent = `${f.name} (${fmtBytes(blob.size)})`;
  try { await Promise.all([dbPut('initrd', initrdEntry), dbPut('disk', null)]); } catch (_) {}
  updateButtons();
});

clearCacheBtn.addEventListener('click', async () => {
  await dbClear().catch(() => {});
  kernelEntry = null;
  initrdEntry = null;
  diskEntry = null;
  upInput.value = '';
  kernelInput.value = '';
  initrdInput.value = '';
  upStatusEl.textContent = 'Not loaded — files stay locally in your browser';
  kernelNameEl.textContent = 'Not selected';
  initrdNameEl.textContent = 'Not selected';
  setStatus('idle', 'Cached firmware cleared');
  updateButtons();
});

bootBtn.addEventListener('click', () => {
  if (worker || unpacking || !kernelEntry || !initrdEntry) return;
  logLines.length = 0;
  consoleLogEl.textContent = 'Starting WebAssembly QEMU...\n';

  const sab = new SharedArrayBuffer(8 + 4096);
  inputCtrl = new Int32Array(sab, 0, 2);
  inputData = new Uint8Array(sab, 8);
  ringMask = inputData.length - 1;

  worker = new Worker('./qemu-worker.js', { type: 'module' });
  glActive = false;
  if (glCanvasEl) { glCanvasEl.remove(); glCanvasEl = null; }
  let offscreen = null;
  if (typeof HTMLCanvasElement.prototype.transferControlToOffscreen === 'function') {
    glCanvasEl = document.createElement('canvas');
    glCanvasEl.width = 800;
    glCanvasEl.height = 480;
    glCanvasEl.className = 'gl-screen hidden';
    displayFrame.insertBefore(glCanvasEl, displayEmpty);
    try {
      offscreen = glCanvasEl.transferControlToOffscreen();
    } catch (_) {
      glCanvasEl.remove();
      glCanvasEl = null;
      offscreen = null;
    }
  }
  worker.onmessage = (ev) => {
    const m = ev.data;
    if (m.type === 'status') {
      setStatus(m.phase === 'running' ? 'ok' : 'idle', m.text);
    } else if (m.type === 'log') {
      appendLog(m.line);
    } else if (m.type === 'gl_frame') {
      if (!glActive && glCanvasEl) {
        glActive = true;
        glCanvasEl.classList.remove('hidden');
      }
      displayEmpty.classList.add('hidden');
      shotBtn.disabled = false;
      setStatus('ok', 'Running in browser (WebGL2)');
      frames++;
      const now = performance.now();
      if (now - lastFpsTs >= 1000) {
        fpsEl.textContent = `${(frames * 1000 / (now - lastFpsTs)).toFixed(1)} fps`;
        frames = 0;
        lastFpsTs = now;
      }
    } else if (m.type === 'screenshot_blob' && m.blob) {
      const url = URL.createObjectURL(m.blob);
      const a = document.createElement('a');
      a.href = url;
      a.download = `cmu-browser-${Date.now()}.png`;
      document.body.appendChild(a);
      a.click();
      a.remove();
      setTimeout(() => URL.revokeObjectURL(url), 5000);
    } else if (m.type === 'frame') {
      if (glActive) return;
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

  const kCopy = kernelEntry.buf.slice(0);
  const initrdBlob = initrdEntry.blob || new Blob([initrdEntry.buf]);
  const rootfsExt2Blob = diskEntry && diskEntry.blob ? diskEntry.blob : null;
  const transfers = [kCopy];
  if (offscreen) transfers.push(offscreen);
  worker.postMessage(
    {
      type: 'boot',
      kernelBuf: kCopy,
      initrdBlob,
      rootfsExt2Blob,
      glCanvas: offscreen,
      inputSab: sab,
      autoAgree: autoAgreeEl.checked,
      ramMb: 1024,
      cpus: 1,
    },
    transfers
  );
  updateButtons();
});

stopBtn.addEventListener('click', () => {
  if (!worker) return;
  worker.terminate();
  worker = null;
  if (glCanvasEl) { glCanvasEl.remove(); glCanvasEl = null; }
  glActive = false;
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
  if (glActive && worker) {
    worker.postMessage({ type: 'screenshot' });
    return;
  }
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
    const [k, i, d, upName] = await Promise.all([dbGet('kernel'), dbGet('initrd'), dbGet('disk'), dbGet('upName')]);
    if (k && k.buf) {
      kernelEntry = k;
      kernelNameEl.textContent = `${k.name} (${fmtBytes(k.buf.byteLength)}, cached)`;
    }
    if (i && (i.blob || i.buf)) {
      initrdEntry = i.blob ? i : { name: i.name, blob: new Blob([i.buf]) };
      initrdNameEl.textContent = `${initrdEntry.name} (${fmtBytes(initrdEntry.blob.size)}, cached)`;
    }
    if (d && d.blob) {
      diskEntry = d;
    }
    if (kernelEntry && initrdEntry) {
      const sz = diskEntry ? fmtBytes(diskEntry.blob.size) + ' ext2' : fmtBytes(initrdEntry.blob.size);
      upStatusEl.textContent = upName
        ? `${upName} (cached — ${sz})`
        : `Cached firmware ready (${sz})`;
    }
  } catch (_) {}
  updateButtons();
})();
