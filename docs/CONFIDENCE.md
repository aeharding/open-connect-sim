# Verification & Confidence Matrix

This document records honestly what is verified on live guest runs versus what is approximated or out of scope.

## Verified End-to-End

| Subsystem | Status | Details |
| :--- | :--- | :--- |
| ARMv7 i.MX6 Linux 3.0.35 kernel boot | Verified | Boots unmodified CMU `zImage` under `qemu-system-arm -M cmu150-ui-console-lab-v1` (`-smp 2 -m 2048` optimal; `-m 1024` also verified to Home Screen) |
| Thermal & power state (`system_mazda_my14`) | Verified | `/proc/deferred_init` registers `thermal_zone0` (`temp=3`, `trip0=105`); `/tmp/lvds_service.pid` + `cmu-audio-stub.sh` trigger `SM_SERVER_CMD_RUNNING` and immediate `SYSTEM_NormalState` (eliminating the 120s boot timeout) |
| Vivante 2D queue (`galcore.ko`) | Verified | Handles `AQFlush`/`0x38xx` 2D commands, inline `WAIT`/`LINK`/`STALL`, and FE completion IRQs with zero GPU faults; unit-tested with C11 ASan/UBSan |
| Clean-room Vivante 2D fast blitter (`libcmu-viv2d-fast.so`) | Verified | Standard `gco2D_*` `LD_PRELOAD` interposer for `wayland-viv-compositor`; verified **70× compositor CPU drop** (`171s` → `2.45s`) and pixel-exact rendering |
| Mesa 18.3.6 Softpipe GLES2/Wayland + Fast Path v2 | Verified | Strict ABI audit (`<= GLIBC_2.11`, `<= GLIBCXX_3.4.14`); handles both RGBA quads and DP4 glyph/mask shaders with **0 shader misses** across full boot |
| `wayland-viv-compositor` + IPU framebuffer | Verified | Renders full 800×480 BGRX frames to VNC and the built-in local HTML5 viewer (`ETag`/`304`, `?wait=1`) |
| Real Mazda Connect HMI (`GuiFramework.js` + `jciMMUI`) | Verified | Full cold boot to 5-icon Home Screen in **`62.2s`**; visually verified Disclaimer, 5-icon Home Screen, **Applications** menu (`3.8s`), and **Settings** tabs (`7.7s`) |
| Interactive touchscreen & Commander Knob (`cmu-input-bridge`) | Verified | Linux `/dev/uinput` (`sim-touch0` + `sim-kbd0`) over `/dev/ttymxc2`; verified Disclaimer tap + live Home Screen Commander Knob `cw`/`ccw` (**`0.29–0.31s`** first paint with `cmu-host-blit-v1`) |
| Live guest `exec` / `push` / `pull` (`cmu-exec-agent`) | Verified | Runs on 4th UART (`/dev/ttymxc3` → `/control/exec.sock`) with UART FIFO pacing; verified live command execution and **`0.67s`** file hot-push into a restored snapshot |
| Live VM Snapshot save & restore + `SimHarness` | Verified | Full `VMStateDescription` + ARMv7 TCG CP15 & i.MX UART migration fixes + zero-copy snapshot initrd; verified **`1.1–1.4s`** resume + full `SimHarness.from_snapshot()` E2E run |
| Builder Dockerfiles (`qemu/Dockerfile` & `mesa/Dockerfile`) | Verified | Built cleanly from `debian:bookworm-slim` with zero missing packages |

## Approximated / Not Modeled

- **3D Hardware GPU (`GC2000`)**: Software-rendered via Mesa Gallium Softpipe rather than emulated Vivante 3D shaders.
- **Audio / DSP / Radio / Bluetooth / Wi-Fi / CAN vehicle signals**: Pruned from the lean HMI `sm.conf` boot graph (only the 21 core HMI services run, with `cmu-audio-stub.sh` satisfying `system_mazda_my14`'s startup state machine).
- **Physical NAND / FlashFX persistence**: Boots from a volatile RAM initramfs (`tmpfs` `/tmp` + volatile `/data`); resets cleanly on every boot unless snapshotted.
- **Real-time panel refresh timing**: Functional 30 Hz framebuffer capture rather than cycle-accurate LVDS/GMSL hardware timing.
- **Software-2D compositor blit mapping**: On stock `libwlxs-viv-output.so` (SHA-256 `36c5ea24...`), `cmu-sim import` applies a deterministic 7-word CPU-memory pointer offset patch to the user's local cached copy so software 2D blits use CPU-accessible memory instead of physical GPU handles.
- **Client-side Browser WASM**: GitHub Pages runs `qemu-system-arm.wasm` 100% client-side in the browser (using `coi-serviceworker.js` for `SharedArrayBuffer`, HTML5 `<canvas>` frame output, and UART2 input ring buffer). Browser TCG runs slower than native x86_64 TCG; see [`docs/GITHUB_PAGES.md`](GITHUB_PAGES.md).
