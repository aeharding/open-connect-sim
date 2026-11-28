# GitHub Pages & Browser WASM Guide

`open-connect-sim` publishes a static site on GitHub Pages (`site/` → `gh-pages` branch):

- **Live URL:** `https://aeharding.github.io/open-connect-sim/`

## What Works on GitHub Pages Today

1. **Zero-Install Remote-Connect HTML5 Mazda Connect Cockpit**:
   - The simulator's built-in HTTP server (`cmu-sim run --web-port 8080`) emits `Access-Control-Allow-Origin: *`, `Access-Control-Allow-Private-Network: true`, `ETag`/`304 Not Modified`, `/api/logs`, and `/api/status`.
   - You can open the hosted GitHub Pages cockpit in any modern browser and connect directly to `http://127.0.0.1:8080` (or a LAN simulator host) — all traffic stays 100% local between your browser and your machine, with zero cloud relay and zero OEM bytes ever leaving your computer.
2. **Live Browser WASM Preflight Check**:
   - Reports real-time browser support for `WebAssembly`, `SharedArrayBuffer`, `crossOriginIsolated` (COOP/COEP), `BigInt`, and `navigator.hardwareConcurrency`.
3. **Interactive Documentation & `SimHarness` Reference**.

## What Is Required for Full Client-Side In-Browser WASM Execution?

Can the entire Mazda Connect CMU eventually run 100% inside a browser tab on GitHub Pages with drag-and-drop BYO firmware? **Yes, with specific engineering & licensing prerequisites:**

| Requirement | Technical Reality & Status |
| :--- | :--- |
| **1. Zero OEM firmware on GitHub Pages** | **Strict rule.** GitHub Pages can never host Mazda's `zImage`, rootfs, or pre-booted RAM snapshots (a snapshot contains live OEM kernel/userspace RAM). Users must load their own local firmware/snapshot via browser File Picker / OPFS — everything stays in client browser memory. |
| **2. COOP / COEP headers for `SharedArrayBuffer`** | GitHub Pages does not let repos set custom HTTP response headers (`Cross-Origin-Opener-Policy: same-origin` / `Cross-Origin-Embedder-Policy: require-corp`), which multi-threaded Emscripten WASM requires. **Standard workaround:** register a subpath-scoped Service Worker (e.g., `coi-serviceworker`) that injects COOP/COEP on reload. |
| **3. 100 MiB per-file GitHub Pages limit** | Compiled `qemu-system-arm.wasm` is ~20–30 MiB (well under 100 MiB). Any user-supplied `initramfs` or snapshot is loaded locally via File Picker / OPFS, never uploaded to Pages. |
| **4. Guest RAM budget vs. Emscripten 2 GiB cap** | Emscripten 32-bit `wasm32` linear memory caps at ~2 GiB (or requires `MEMORY64`). We empirically verified that the stock kernel reserves `~599 MiB` for fixed DMA/IPU/GPU/VPU carveouts: **`-m 1024`** (`449 MiB` available) boots cleanly to the full 5-icon Home Screen (`102.4s`), fitting inside a 2 GiB `wasm32` cap, whereas `-m 768`/`-m 512` cannot unpack the `314 MiB` uncompressed initramfs alongside the kernel carveout (unless migrated to a block-backed squashfs rootfs). |
| **5. GPL-2.0-or-later compliance for WASM binaries** | `qemu-system-arm.wasm` links QEMU (GPL-2.0). Any browser/Emscripten C glue inside QEMU must remain `GPL-2.0-or-later` (never mixed with `AGPL-3.0`), and publishing compiled `.wasm` on GitHub Pages triggers GPLv2's corresponding-source offer (`qemu/sources.lock.json` + exact patches + build scripts). |
| **6. Remaining QEMU WASM porting work** | Upstream QEMU in `qemu/sources.lock.json` already pins `ktock/qemu-wasm`. Remaining pieces are: (a) an `#ifdef __EMSCRIPTEN__` canvas blit + UART2 input bridge in `functional_fb_console.qemu.c`, and (b) portable `VMState` serialization across `x86_64` ↔ `wasm` snapshots. |
| **7. Performance expectation** | Browser WASM TCG runs ~3–6× slower than native x86_64 TCG. With our native cold boot already down to ~62s (and ~1–2s snapshot resume), native Docker/Linux remains the primary fast path for daily development and CI, while browser WASM will serve as a zero-install demo / portable viewer once wired up. |

## Publishing Updates to `gh-pages`

Because `site/` is pure static HTML/CSS/JS with zero build step, deploying to GitHub Pages is simply publishing the contents of `site/` to the `gh-pages` branch (or configuring GitHub Actions Pages deployment if using a workflow-scoped token).
