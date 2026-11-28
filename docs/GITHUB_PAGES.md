# GitHub Pages & Browser WebAssembly

The [GitHub Pages site](https://aeharding.github.io/open-connect-sim/) runs the full Mazda Connect CMU simulator **100% client-side in your browser** via WebAssembly (`qemu-system-arm.wasm`) — no backend server, no Docker container, and no network relay required.

## How it works

1. **Client-side WebAssembly QEMU (`wasm/qemu-system-arm.{js,wasm}`):**
   - Compiled from the exact same `qemu/` board (`cmu150-ui-console-lab-v1` + `cmu-host-blit-v1`) using Emscripten 4.0.23 (`wasm64` lowered with `--enable-wasm64-32bit-address-limit`, `-sPROXY_TO_PTHREAD=1`, `-sMEMORY64=2`, `-sTOTAL_MEMORY=2GB`).
   - Completed 800×480 frames are transferred directly from the QEMU Web Worker to an HTML5 `<canvas>`.
   - Touch drags, Commander Knob buttons, and keyboard shortcuts write into a lock-free `SharedArrayBuffer` ring buffer drained by QEMU's UART2 (`/dev/ttymxc2`) `cmu-input-bridge`.
2. **Cross-origin isolation on GitHub Pages (`coi-serviceworker.js`):**
   - Multi-threaded WebAssembly (`SharedArrayBuffer` + pthreads) requires `Cross-Origin-Opener-Policy: same-origin` and `Cross-Origin-Embedder-Policy: require-corp`.
   - Because GitHub Pages does not allow custom HTTP response headers, a subpath-scoped Service Worker (`site/coi-serviceworker.js`) injects these headers automatically on first load.
3. **Bring-your-own firmware (zero OEM bytes hosted):**
   - Users pick their own local `zImage` and prepared `initramfs.cpio` (or `.cpio.gz`) via the browser file picker.
   - Files are cached locally in the browser's `IndexedDB` (`open-connect-sim-fw`) for convenient reloads and never leave your machine.

## Preparing firmware for browser boot

Because the stock CMU rootfs requires Mesa Softpipe and `cmu-input-bridge` to render and accept input under QEMU, prepare the runtime `initramfs.cpio` once using the local CLI:

```sh
./cmu-sim build-mesa --rootfs /path/to/cmu-rootfs
./cmu-sim import --rootfs /path/to/cmu-rootfs --kernel /path/to/zImage
```

Then either run `./cmu-sim run --name browser --timeout 1` (or pass `--mod-dir` to bake in your app) and load:
- Kernel: `~/.cache/open-connect-sim/firmware/zImage`
- Initramfs: `~/.cache/open-connect-sim/runs/<name>/initramfs.cpio`

Tip: Gzipping the initramfs (`gzip -c initramfs.cpio > initramfs.cpio.gz`) reduces browser storage from ~314 MiB to ~120 MiB at the cost of a slightly longer in-guest kernel unpack.

## Rebuilding `qemu-system-arm.wasm` from source

`qemu-system-arm.wasm` and `qemu-system-arm.js` are distributed under **GPL-2.0-or-later** (`qemu/LICENSE`). Exact upstream source pins, patches, board overlay files, and the Emscripten build script live in [`qemu/`](../qemu/):

- Source manifest: [`qemu/sources.lock.json`](../qemu/sources.lock.json)
- Board & device overlay: [`qemu/overlay/`](../qemu/overlay/)
- QEMU patches: [`qemu/patches/cmu-qemu.patch`](../qemu/patches/cmu-qemu.patch)
- Build script: [`qemu/build_qemu_wasm.sh`](../qemu/build_qemu_wasm.sh)

The `main` branch remains 100% source/text-only (`site/wasm/` is gitignored); compiled `wasm/qemu-system-arm.{js,wasm}` artifacts are published only on the `gh-pages` branch alongside `site/`.

## Performance note

Browser WebAssembly TCG runs slower than native x86_64 TCG. For fast daily development (~62s cold boot, ~1.3s snapshot restore, ~0.3s Commander Knob response) and automated CI testing (`SimHarness`), use the native `./cmu-sim` CLI.
