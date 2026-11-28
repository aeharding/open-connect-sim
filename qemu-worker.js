// SPDX-License-Identifier: AGPL-3.0-or-later
// Dedicated Web Worker running qemu-system-arm.wasm 100% client-side in the browser.
import createQemuArm from './wasm/qemu-system-arm.js';

const KERNEL_CMDLINE =
  'console=ttymxc1,115200 lpj=8495104 ldb=sin0 loglevel=3 quiet ' +
  'usbcore.authorized_default=0 panic=0 mxc_vpu_mempool.max_instances=3 ' +
  'rdinit=/cmu-sim-init';

let inputCtrl = null; // Int32Array [head, tail]
let inputData = null; // Uint8Array [ringSize]
let ringMask = 0;
let autoAgree = true;
let agreeSent = false;
let lineBuf = '';
let running = false;

function pushInputLocal(str) {
  if (!inputCtrl || !inputData) return;
  const bytes = new TextEncoder().encode(str);
  let head = Atomics.load(inputCtrl, 0);
  const tail = Atomics.load(inputCtrl, 1);
  for (let i = 0; i < bytes.length; i++) {
    const next = (head + 1) & ringMask;
    if (next === tail) break;
    inputData[head] = bytes[i];
    head = next;
  }
  Atomics.store(inputCtrl, 0, head);
}

function emitLog(text, isErr = false) {
  lineBuf += text;
  let nl;
  while ((nl = lineBuf.indexOf('\n')) !== -1) {
    const line = lineBuf.slice(0, nl).replace(/\r$/, '');
    lineBuf = lineBuf.slice(nl + 1);
    if (!line) continue;
    if (isErr && (
      line.includes('CMU_VIP_STARTUP ') ||
      line.includes('CMU_FFB_CONSOLE ') ||
      line.includes('CMU_FUNCTIONAL_FB ') ||
      line.includes('CMU_VIVANTE_QUEUE ') ||
      line.includes('CMU_SERIAL_PANEL ')
    )) {
      continue;
    }
    postMessage({ type: 'log', line });
    if (line.includes('CMU_SIM_BOOT stage=mounts_done')) {
      postMessage({ type: 'status', phase: 'running', text: 'Loading kernel modules...' });
    } else if (line.includes('CMU_SIM_BOOT stage=wayland_ready')) {
      postMessage({ type: 'status', phase: 'running', text: 'Starting Mazda Connect HMI...' });
    } else if (line.includes('CMU_LAB_OPERA_LAUNCH')) {
      postMessage({ type: 'status', phase: 'running', text: 'Starting Opera HMI...' });
    }
    if (autoAgree && !agreeSent && line.includes('template transition complete for Dialog3Tmplt1')) {
      agreeSent = true;
      setTimeout(() => {
        pushInputLocal('tap 400 415\n');
        postMessage({ type: 'log', line: '[browser] Auto-accepted Disclaimer (tap 400 415)' });
      }, 300);
    }
  }
}

self.onmessage = async (ev) => {
  const msg = ev.data;
  if (!msg || msg.type !== 'boot' || running) return;
  running = true;
  agreeSent = false;
  autoAgree = Boolean(msg.autoAgree);

  inputCtrl = new Int32Array(msg.inputSab, 0, 2);
  inputData = new Uint8Array(msg.inputSab, 8);
  ringMask = inputData.length - 1;

  try {
    postMessage({ type: 'status', phase: 'loading', text: 'Loading WebAssembly QEMU (~10 MiB)...' });
    let mod = null;
    const getHeapU8 = () => (mod.HEAPU8 ? mod.HEAPU8 : new Uint8Array(mod.wasmMemory.buffer));
    mod = await createQemuArm({
      noInitialRun: true,
      locateFile: (path) => `./wasm/${path}`,
      print: (s) => emitLog(String(s) + '\n', false),
      printErr: (s) => emitLog(String(s) + '\n', true),
      onCmuFrame(ptr, w, h) {
        const bytes = w * h * 4;
        const copy = getHeapU8().slice(ptr, ptr + bytes);
        postMessage(
          { type: 'frame', width: w, height: h, rgba: copy.buffer },
          [copy.buffer]
        );
      },
      pollCmuInput(ptr, maxLen) {
        if (!inputCtrl || !inputData || maxLen <= 0) return 0;
        const head = Atomics.load(inputCtrl, 0);
        let tail = Atomics.load(inputCtrl, 1);
        let count = 0;
        const heap = getHeapU8();
        while (tail !== head && count < maxLen) {
          heap[ptr + count] = inputData[tail];
          tail = (tail + 1) & ringMask;
          count++;
        }
        if (count > 0) {
          Atomics.store(inputCtrl, 1, tail);
        }
        return count;
      },
    });

    postMessage({ type: 'status', phase: 'mounting', text: 'Staging local firmware in memory...' });
    mod.FS.mkdirTree('/guest');
    mod.FS.writeFile('/guest/zImage', new Uint8Array(msg.kernelBuf));
    const initrdArr = msg.initrdBlob
      ? new Uint8Array(await msg.initrdBlob.arrayBuffer())
      : new Uint8Array(msg.initrdBuf);
    mod.FS.writeFile('/guest/initramfs.cpio', initrdArr);

    const args = [
      '-no-user-config',
      '-nodefaults',
      '-M', 'cmu150-ui-console-lab-v1',
      '-m', String(msg.ramMb || 1024),
      '-smp', String(msg.cpus || 1),
      '-accel', 'tcg,thread=single',
      '-display', 'none',
      '-monitor', 'none',
      '-serial', 'null',
      '-serial', 'stdio',
      '-serial', 'null',
      '-serial', 'null',
      '-nic', 'none',
      '-kernel', '/guest/zImage',
      '-initrd', '/guest/initramfs.cpio',
      '-append', KERNEL_CMDLINE,
    ];
    if (msg.snapshotBuf) {
      mod.FS.writeFile('/guest/snapshot.in', new Uint8Array(msg.snapshotBuf));
      args.push('-incoming', 'file:/guest/snapshot.in');
    }

    postMessage({ type: 'status', phase: 'running', text: 'Booting ARMv7 CMU in browser...' });
    mod.callMain(args);
  } catch (err) {
    postMessage({
      type: 'error',
      message: err && err.message ? err.message : String(err),
    });
  }
};
