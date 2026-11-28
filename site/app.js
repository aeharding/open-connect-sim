// SPDX-License-Identifier: AGPL-3.0-or-later
(() => {
  const backendInput = document.getElementById('backendUrl');
  const connectBtn = document.getElementById('connectBtn');
  const screenEl = document.getElementById('screen');
  const wrapEl = document.getElementById('screenWrap');
  const placeholderEl = document.getElementById('placeholder');
  const dotEl = document.getElementById('dot');
  const stateEl = document.getElementById('state');
  const fpsEl = document.getElementById('fps');
  const coordsEl = document.getElementById('coords');
  const inputLogEl = document.getElementById('inputLog');
  const consoleEl = document.getElementById('console');
  const consoleDetails = document.getElementById('consoleDetails');

  function parseSafeBackend(raw) {
    try {
      const u = new URL(String(raw || '').trim());
      if (u.protocol !== 'http:' && u.protocol !== 'https:') return '';
      return u.origin + u.pathname.replace(/\/+$/, '');
    } catch (_) {
      return '';
    }
  }

  const params = new URLSearchParams(location.search);
  const paramBackend = parseSafeBackend(params.get('backend'));
  if (paramBackend) backendInput.value = paramBackend;

  let baseUrl = '';
  let active = false;
  let lastEtag = null;
  let pendingUrl = null;
  let frameAbort = null;
  let updates = 0;
  let lastFpsTs = performance.now();
  let dragging = false;
  let lastMoveTs = 0;
  let inputChain = Promise.resolve();

  function setStatus(ok, text) {
    dotEl.classList.toggle('ok', ok);
    stateEl.textContent = text;
  }

  function showRipple(ev) {
    const r = wrapEl.getBoundingClientRect();
    const el = document.createElement('div');
    el.className = 'ripple';
    el.style.left = (ev.clientX - r.left) + 'px';
    el.style.top = (ev.clientY - r.top) + 'px';
    wrapEl.appendChild(el);
    setTimeout(() => el.remove(), 460);
  }

  function postInput(body) {
    if (!active || !baseUrl) {
      inputLogEl.textContent = 'Connect to a local cmu-sim instance first';
      return;
    }
    const targetBase = baseUrl;
    inputChain = inputChain.then(async () => {
      if (!active || targetBase !== baseUrl) return;
      try {
        const r = await fetch(`${targetBase}/api/input`, {
          method: 'POST',
          headers: {'Content-Type': 'application/json'},
          body: JSON.stringify(body),
        });
        const j = await r.json();
        inputLogEl.textContent = j.ok ? `${body.cmd}: ${j.response}` : `err: ${j.error}`;
      } catch (e) {
        inputLogEl.textContent = `input err: ${e.message || e}`;
      }
    });
  }

  function mapCoords(ev) {
    const r = screenEl.getBoundingClientRect();
    const x = Math.max(0, Math.min(799, Math.round((ev.clientX - r.left) * (800 / r.width))));
    const y = Math.max(0, Math.min(479, Math.round((ev.clientY - r.top) * (480 / r.height))));
    coordsEl.textContent = `x:${x} y:${y}`;
    return {x, y};
  }

  document.querySelectorAll('[data-key]').forEach(btn => {
    btn.addEventListener('click', () => postInput({cmd: 'key', key: btn.dataset.key}));
  });
  document.getElementById('pingBtn').addEventListener('click', () => postInput({cmd: 'ping'}));
  document.getElementById('shotBtn').addEventListener('click', async () => {
    if (!active || !baseUrl) return;
    try {
      const r = await fetch(`${baseUrl}/api/frame.png`, {cache: 'no-store'});
      if (!r.ok) {
        inputLogEl.textContent = `screenshot err: HTTP ${r.status}`;
        return;
      }
      const blob = await r.blob();
      const blobUrl = URL.createObjectURL(blob);
      const a = document.createElement('a');
      a.href = blobUrl;
      a.download = `cmu-screenshot-${Date.now()}.png`;
      document.body.appendChild(a);
      a.click();
      a.remove();
      setTimeout(() => URL.revokeObjectURL(blobUrl), 5000);
    } catch (e) {
      inputLogEl.textContent = `screenshot err: ${e.message || e}`;
    }
  });

  screenEl.addEventListener('pointerdown', ev => {
    if (!active) return;
    ev.preventDefault();
    dragging = true;
    screenEl.setPointerCapture(ev.pointerId);
    showRipple(ev);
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
    if (!active) return;
    if (ev.target && ['INPUT', 'TEXTAREA'].includes(ev.target.tagName)) return;
    const map = {
      ArrowUp: 'up', ArrowDown: 'down', ArrowLeft: 'left', ArrowRight: 'right',
      Enter: 'enter', Backspace: 'back', Escape: 'esc', Home: 'home',
      m: 'cw', M: 'cw', n: 'ccw', N: 'ccw',
    };
    if (map[ev.key]) {
      ev.preventDefault();
      postInput({cmd: 'key', key: map[ev.key]});
    }
  });

  connectBtn.addEventListener('click', () => {
    if (active) {
      active = false;
      baseUrl = '';
      lastEtag = null;
      if (frameAbort) { frameAbort.abort(); frameAbort = null; }
      connectBtn.textContent = 'Connect';
      placeholderEl.classList.remove('hidden');
      setStatus(false, 'Disconnected');
      return;
    }
    const safe = parseSafeBackend(backendInput.value);
    if (!safe) {
      setStatus(false, 'Invalid URL (use http:// or https://)');
      return;
    }
    baseUrl = safe;
    backendInput.value = safe;
    active = true;
    lastEtag = null;
    connectBtn.textContent = 'Disconnect';
    setStatus(false, 'Connecting...');
  });

  async function pollFrames() {
    while (true) {
      if (!active || !baseUrl) {
        await new Promise(res => setTimeout(res, 250));
        continue;
      }
      const reqBase = baseUrl;
      frameAbort = new AbortController();
      try {
        const headers = lastEtag ? {'If-None-Match': lastEtag} : {};
        const r = await fetch(`${reqBase}/api/frame.png`, {
          cache: 'no-store',
          headers,
          signal: frameAbort.signal,
        });
        if (!active || reqBase !== baseUrl) continue;
        if (r.status === 200) {
          lastEtag = r.headers.get('ETag');
          const blob = await r.blob();
          if (!active || reqBase !== baseUrl) continue;
          const url = URL.createObjectURL(blob);
          screenEl.src = url;
          placeholderEl.classList.add('hidden');
          if (pendingUrl) URL.revokeObjectURL(pendingUrl);
          pendingUrl = url;
          setStatus(true, 'Live');
          updates++;
        } else if (r.status === 304) {
          setStatus(true, 'Live');
        } else {
          setStatus(false, 'Waiting for framebuffer...');
          await new Promise(res => setTimeout(res, 400));
          continue;
        }
        const now = performance.now();
        if (now - lastFpsTs >= 1000) {
          fpsEl.textContent = (updates * 1000 / (now - lastFpsTs)).toFixed(1) + ' upd/s';
          updates = 0; lastFpsTs = now;
        }
        await new Promise(res => setTimeout(res, 120));
      } catch (e) {
        if (!active || reqBase !== baseUrl || (e && e.name === 'AbortError')) continue;
        setStatus(false, 'Unreachable (start cmu-sim locally)');
        await new Promise(res => setTimeout(res, 900));
      }
    }
  }

  async function pollLogs() {
    while (true) {
      if (active && baseUrl && consoleDetails.open) {
        const reqBase = baseUrl;
        try {
          const r = await fetch(`${reqBase}/api/logs`, {cache: 'no-store'});
          if (active && reqBase === baseUrl && r.ok) {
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

  // Browser WASM preflight check (DOM-safe, no innerHTML)
  const pfEl = document.getElementById('wasmPreflight');
  let wasmMemOk = false;
  try {
    new WebAssembly.Memory({initial: 1, maximum: 2, shared: false});
    wasmMemOk = true;
  } catch (_) {}
  const cores = navigator.hardwareConcurrency || 0;
  const checks = [
    ['WebAssembly', typeof WebAssembly === 'object', 'Supported', 'Unsupported'],
    ['SharedArrayBuffer', typeof SharedArrayBuffer === 'function', 'Supported', 'Needs Isolation SW / Host'],
    ['crossOriginIsolated (COOP/COEP)', Boolean(window.crossOriginIsolated), 'Isolated', 'Needs Isolation SW'],
    ['BigInt & Web Workers', typeof BigInt === 'function' && typeof Worker === 'function', 'Supported', 'Unsupported'],
    ['Wasm Memory Allocation', wasmMemOk, `OK (${cores || '?'} logical CPUs)`, 'Failed'],
  ];
  pfEl.replaceChildren();
  for (const [name, ok, okLabel, warnLabel] of checks) {
    const li = document.createElement('li');
    const s1 = document.createElement('span');
    s1.textContent = name;
    const s2 = document.createElement('span');
    s2.className = ok ? 'ok-tag' : 'warn-tag';
    s2.textContent = ok ? okLabel : warnLabel;
    li.append(s1, s2);
    pfEl.appendChild(li);
  }

  if (params.get('autoconnect') === '1' && paramBackend) {
    connectBtn.click();
  }
  pollFrames();
  pollLogs();
})();
