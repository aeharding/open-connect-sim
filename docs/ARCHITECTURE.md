# Architecture

`open-connect-sim` runs the real ARMv7 Mazda Connect CMU software stack inside a custom `qemu-system-arm` i.MX6 board (`cmu150-ui-console-lab-v1`) without requiring physical hardware or distributing any OEM binaries.

## System Overview

```text
Host (Linux / Docker)
├── cmu-sim CLI & orchestrator (AGPL-3.0-or-later)
│   ├── HTML5 Web Viewer (HTTP -> live VNC PNG + /api/input JSON)
│   ├── VncClient (RFB 3.8 over UNIX socket)
│   ├── InputBridgeClient (line protocol over /control/input.sock)
│   └── QmpClient (QEMU Machine Protocol -> live VM snapshot save/restore)
│
└── qemu-system-arm -M cmu150-ui-console-lab-v1 (GPL-2.0-or-later, out-of-process)
    ├── i.MX6Q/DL dual-core ARM Cortex-A9 (TCG multi-threaded)
    ├── cmu-functional-fb-v1 + cmu-functional-fb-console (IPU BG23 800x480 -> VNC)
    ├── cmu-vivante-control-v10 + vivante_queue (GC320 2D command queue + FE events)
    ├── cmu-serial-panel-v1 (UART0 / ttymxc0 LVDS panel reply peer)
    ├── cmu-vip-startup-cadence-v5 (ECSPI2 VIP/CAN startup handshake peer)
    ├── cmu-tempmon + cmu-caam + cmu-apbh/gpmi + cmu-empty-hub-v1
    └── UART2 (/dev/ttymxc2) <-> /control/input.sock
```

## Inside the Guest

1. **Fast Init (`/cmu-sim-init`)**:
   - Mounts `/proc`, `/sys`, `/dev`, `/tmp` and triggers `/proc/deferred_init` so `anatop_thermal_init` registers `thermal_zone0` (preventing `system_mazda_my14` over-temperature standby).
   - Loads only the essential kernel modules (`com_jci`, `nvram`, `evdev`, `uinput`, `spidev`, `cmu_io`, `galcore`).
   - Launches `cmu-input-bridge` on `/dev/ttymxc2`, creating `/dev/input/sim-touch0` (`800×480` absolute touchscreen) and `/dev/input/sim-kbd0` (Commander Knob keycodes).
   - Starts D-Bus, `wayland-viv-compositor` (configured with `initial-visibility = show` and `sim-touch0`/`sim-kbd0`), `lvds_service`, `vim_app`, and Service Manager (`sm`) with a pruned 20-service HMI graph.

2. **Mesa 18.3.6 Gallium Softpipe GLES2 Stack**:
   - The CMU's `galcore.ko` + Vivante GC320 2D queue handles Wayland surface flips and composition, while Opera's WebGL/compositor GLES2 calls run cleanly on a software Gallium Softpipe stack (`libEGL`, `libGLESv2`, `libglapi`, `libwayland-egl`, `swrast_dri.so`) installed under `/opt/cmu-lab-gl/lib`.
   - Cross-compiled against a Debian Squeeze `armel` (`glibc 2.11`, Linux `2.6.32` headers) sysroot and linked strictly against the CMU's `libstdc++.so.6.0.14` / `libgcc_s.so.1` / `libffi.so.6.0.1` so every symbol satisfies `<= GLIBC_2.11` and `<= GLIBCXX_3.4.14`.
   - Opera is launched with built-in flags `--noHWAccel --noWatchdogs`, and `ivi-shell -a JCI_OPERA_PRIMARY:255 -f JCI_OPERA_PRIMARY` sets primary surface opacity visible.

3. **Opera / MMUI Readiness & Watchdog Guard (`cmu-wait-opera` + `libcmu-mmui-nowatchdog.so`)**:
   - Under TCG emulation, Opera takes longer to parse `GuiFramework.js` and paint CSS crossfade transitions than `jciMMUI`'s default 30-second health-check timeout.
   - `cmu-wait-opera` listens on `127.0.0.1:2700`, catches Opera's first WebSocket probe, waits a short settle window, then signals `sm` to start `jciMMUI` so `jciMMUI` connects cleanly on its first attempt.
   - `libcmu-mmui-nowatchdog.so` (`LD_PRELOAD`, activating strictly inside `svcjcimmui`) suppresses `UIA_SYSTEM_healthCheckTimer_cb`'s `exit(1)` reboot trigger if a software-rendered frame briefly exceeds 30 seconds.

4. **Performance Optimizations**:
   - **Uncompressed pruned initramfs**: removing ~107 MiB of non-HMI assets (navigation maps, voice packs, GStreamer plugins, demos) and skipping gzip decompression cuts kernel initramfs unpack from ~32s to ~2s (`15.3s` to `mounts_done`, `18.5s` to `sm_launched`).
   - **Mesa Softpipe pure-integer 2D textured-quad fast path (`mesa/patches/softpipe-2d-fastpath.patch`)**: intercepts Opera's 5-instruction TGSI fragment shader (`texture2D(src, tc) * vert_color`) for axis-aligned 2D quads directly on `cbuf_cache[0]` using integer 16.16 fixed-point stepping, `memcpy`/R↔B swizzle, and integer `SRC_OVER` alpha blending (with automatic fallback to full Softpipe for any unsupported shader/transform/format; toggleable via `CMU_SP_NO_FASTPATH=1`). Cuts cold boot to Disclaimer by ~45 seconds and accelerates live UI repaints dramatically.
   - **QEMU BQL / display efficiency**:
     - `vivante_queue` polls parked command rings at 200 Hz (5 ms) instead of 10 kHz (100 µs).
     - `functional_fb` transfers all 480 rows in one contiguous RCU RAM read per 30 Hz frame tick instead of 30 timers × 480 row lookups.
     - `functional_fb_console` fast-skips FNV hashing and `dpy_gfx_update()` when framebuffer pixels are unchanged.
   - **Live VM Snapshots (`VMStateDescription` + upstream ARM TCG migration fixes)**:
     - All custom CMU QEMU devices implement pointer-safe `VMStateDescription` migration.
     - Fixes two upstream QEMU migration bugs required for live ARMv7 TCG resume: preserving `CP_REG_AA32_NS_MASK` (Secure banked CP15 registers such as `SCTLR_S`/`DACR_S`/`TTBR0_S`) under `!kvm_enabled()` in `target/arm/helper.c`, and migrating `ucr2` + re-triggering `imx_update()` in `hw/char/imx_serial.c`.
     - Restores a booted 5-icon Mazda Connect Home Screen in **1.1–1.9 seconds** (`1.7s` save).
