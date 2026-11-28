# GitHub Pages & Browser WebAssembly

The [GitHub Pages playground](https://aeharding.github.io/open-connect-sim/) runs the Mazda Connect CMU simulator **100% client-side in your browser** via WebAssembly (`qemu-system-arm.wasm`) — no backend server, no Docker container, and no CLI required.

## How it works

1. **Direct `.up` firmware unpacking in the browser (`site/up-unpacker.js`):**
   - Drop or select a Mazda Connect `.up` update package (`cmu150_NA_74.00.324A_update.up`).
   - Using `File.slice()` + streaming ZipCrypto + `DecompressionStream('gzip')`, the browser reads only the ZIP Central Directory, Linux kernel (`zImage`), and `rootfs.tar.gz` — skipping the ~760 MiB of non-HMI update blobs.
   - As `rootfs.tar.gz` streams in, the browser prunes unused non-HMI directories, patches `compositor.conf`, `sm.conf`, and `libwlxs-viv-output.so` (verified by SHA-256), writes a bootable CPIO `newc` initramfs, and appends the open-source Mesa Softpipe + input helper overlay (`wasm/overlay.cpio.gz`, ~2.5 MiB, zero OEM bytes).
   - The prepared kernel and initramfs are cached locally in `IndexedDB` (`open-connect-sim-fw`) so reloads boot immediately without re-unpacking, and firmware bytes never leave your machine.
2. **Client-side WebAssembly QEMU (`wasm/qemu-system-arm.{js,wasm}`):**
   - Compiled from [`qemu/`](../qemu/) (`cmu150-ui-console-lab-v1` + `cmu-host-blit-v1`) using Emscripten 4.0.23 (`--enable-wasm64-32bit-address-limit`, `-sPROXY_TO_PTHREAD=1`, `-sMEMORY64=2`, `-sTOTAL_MEMORY=2GB`, `-sSTACK_SIZE=2MB`).
   - Completed 800×480 frames transfer directly from the QEMU Web Worker to an HTML5 `<canvas>`.
   - Touch drags, Commander Knob buttons, and keyboard shortcuts write into a lock-free `SharedArrayBuffer` ring buffer drained by UART2 (`/dev/ttymxc2`).
3. **Cross-origin isolation on GitHub Pages (`site/coi-serviceworker.js`):**
   - Injects `Cross-Origin-Opener-Policy: same-origin` and `Cross-Origin-Embedder-Policy: require-corp` automatically via a subpath-scoped Service Worker so `SharedArrayBuffer` + Emscripten pthreads work on static GitHub Pages hosting.

## Rebuilding `qemu-system-arm.wasm` from source

`qemu-system-arm.wasm` and `qemu-system-arm.js` are distributed under **GPL-2.0-or-later** ([`qemu/LICENSE`](../qemu/LICENSE)). Exact upstream source pins, patches, board overlay files, and the Emscripten build script live in [`qemu/`](../qemu/):

- Source manifest: [`qemu/sources.lock.json`](../qemu/sources.lock.json)
- Board & device overlay: [`qemu/overlay/`](../qemu/overlay/)
- QEMU patches: [`qemu/patches/cmu-qemu.patch`](../qemu/patches/cmu-qemu.patch)
- Build script: [`qemu/build_qemu_wasm.sh`](../qemu/build_qemu_wasm.sh)

The `main` branch remains 100% source/text-only (`site/wasm/` is gitignored); compiled `wasm/qemu-system-arm.{js,wasm}` and `wasm/overlay.cpio.gz` artifacts are published only on the `gh-pages` branch alongside `site/`.
