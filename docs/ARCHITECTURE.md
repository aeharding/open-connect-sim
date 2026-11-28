# Architecture

`open-connect-sim` runs the real ARMv7 Mazda Connect CMU software stack inside a custom `qemu-system-arm` i.MX6 board (`cmu150-ui-console-lab-v1`) without requiring physical hardware or distributing any OEM binaries.

## System Overview

```text
Host (Linux / Docker)
├── cmu-sim CLI, SimHarness & orchestrator (AGPL-3.0-or-later)
│   ├── HTML5 Web Viewer (HTTP -> ETag/304 VNC PNG, /api/input, /api/logs, CORS+PNA)
│   ├── VncClient (RFB 3.8 over UNIX/TCP socket, >108B path safe via /proc/self/fd)
│   ├── InputBridgeClient (line protocol over /control/input.sock)
│   ├── ExecAgentClient (base64 exec/push/pull over /control/exec.sock)
│   └── QmpClient (QEMU Machine Protocol -> live VM snapshot save/restore)
│
└── qemu-system-arm -M cmu150-ui-console-lab-v1 (GPL-2.0-or-later, out-of-process)
    ├── i.MX6Q/DL dual-core ARM Cortex-A9 (TCG multi-threaded, -smp 2 -m 2048)
    ├── cmu-functional-fb-v1 + cmu-functional-fb-console (IPU BG23 800x480 -> VNC)
    ├── cmu-host-blit-v1 (0x02290000 stateless host-native 2D/quad/memcpy/memset offload)
    ├── cmu-vivante-control-v10 + vivante_queue (GC320 2D command queue + FE events)
    ├── cmu-serial-panel-v1 (UART0 / ttymxc0 LVDS panel reply peer)
    ├── cmu-vip-startup-cadence-v5 (ECSPI2 VIP/CAN startup handshake peer)
    ├── cmu-tempmon + cmu-caam + cmu-apbh/gpmi + cmu-empty-hub-v1
    ├── UART1 (/dev/ttymxc1) <-> host stdio / uart.log
    ├── UART2 (/dev/ttymxc2) <-> /control/input.sock (cmu-input-bridge)
    └── UART3 (/dev/ttymxc3) <-> /control/exec.sock  (cmu-exec-agent)
```

## Inside the Guest

1. **Fast Init (`/cmu-sim-init`)**:
   - Mounts `/proc`, `/sys`, `/dev`, `/tmp` and triggers `/proc/deferred_init` so `anatop_thermal_init` registers `thermal_zone0` (preventing `system_mazda_my14` over-temperature standby).
   - Loads only the essential kernel modules (`com_jci`, `nvram`, `evdev`, `uinput`, `spidev`, `cmu_io`, `galcore`).
   - Launches `cmu-input-bridge` on `/dev/ttymxc2` (creating `/dev/input/sim-touch0` and `/dev/input/sim-kbd0`) and `cmu-exec-agent` on `/dev/ttymxc3`.
   - Starts D-Bus, `wayland-viv-compositor` (preloaded with `libcmu-viv2d-fast.so`, configured with `initial-visibility = show` and `sim-touch0`/`sim-kbd0`), `lvds_service` (recording `/tmp/lvds_service.pid`), `vim_app`, and Service Manager (`sm`) with a pruned 21-service HMI graph (including `cmu-audio-stub.sh` sequenced after `jciMMUI` so `SM_SERVER_CMD_RUNNING` transitions `system_mazda_my14` into `SYSTEM_NormalState` immediately instead of waiting on a 120s boot timeout).

2. **Mesa 18.3.6 Gallium Softpipe GLES2 Stack + Fast Path v2**:
   - Opera's WebGL/compositor GLES2 calls run cleanly on a software Gallium Softpipe stack (`libEGL`, `libGLESv2`, `libglapi`, `libwayland-egl`, `swrast_dri.so`) installed under `/opt/cmu-lab-gl/lib`.
   - Cross-compiled against a Debian Squeeze `armel` (`glibc 2.11`, Linux `2.6.32` headers) sysroot and linked strictly against the CMU's `libstdc++.so.6.0.14` / `libgcc_s.so.1` / `libffi.so.6.0.1` so every symbol satisfies `<= GLIBC_2.11` and `<= GLIBCXX_3.4.14`.
   - `mesa/patches/softpipe-2d-fastpath.patch` intercepts **both** Opera's 5-instruction RGBA quad shader (`shader_mode == 0`) **and** its 6-instruction DP4 glyph/mask shader (`shader_mode == 1`, including `A8`/`L8`/`I8`/`R8` glyph masks), rasterizing directly to `cbuf_cache[0]` via 16.16 fixed-point stepping and integer `SRC_OVER` blending while eliminating Softpipe's unconditional 64 KiB float tile clear per draw (`cmu_flush_cbuf_fast()`). Observed **0 shader misses** across the full boot. Toggleable via `CMU_SP_NO_FASTPATH=1` / instrumented via `CMU_SP_STATS=1`.

3. **Host-Native 2D/Quad/Memory Offload (`cmu-host-blit-v1` + `libcmu-viv2d-fast.so` + `libcmu-fastmem.so`)**:
   - Live guest `/proc/*/stat` profiling revealed `wayland-viv-compositor` consumed **92% of total guest CPU** inside `libGAL-wl.so`, followed by `swrast_dri.so` pixel loops and large `libc` `memcpy`/`memset` calls inside Opera.
   - `cmu-host-blit-v1` (GPL-2.0-or-later QEMU MMIO device at `0x02290000`) provides a stateless, lock-free single-write doorbell: guest userspace (`swrast_dri.so`, `libcmu-viv2d-fast.so`, and `libcmu-fastmem.so`) fills a stack-allocated 64-byte descriptor, pre-touches 4 KiB pages, and executes one atomic MMIO write. QEMU maps the guest RAM pages once, executes `OP_FILL`, `OP_BLIT_2D`, `OP_QUAD_2D`, `OP_MEMCPY`, or `OP_MEMSET` directly on the native host CPU (~20 GB/s vs. ~15 MB/s in ARM TCG), marks written pages dirty for live migration, and falls back transparently to ARM C if unavailable.
   - Drops compositor CPU usage by **70×** (`171.1s` → `2.45s`), drops Opera `swrast_dri.so` CPU share from **58% → 8%**, accelerates Commander Knob Home Screen repaints from `5.5s` to **`0.29–0.40s`**, and accelerates Settings launch from `7.7s` to **`5.5s`**.

4. **Opera / MMUI Readiness & Watchdog Guard (`cmu-wait-opera` + `libcmu-mmui-nowatchdog.so`)**:
   - `cmu-wait-opera` listens on `127.0.0.1:2700`, catches Opera's first WebSocket probe, waits a short settle window (`2s`), then signals `sm` to start `jciMMUI` so `jciMMUI` connects cleanly on its first attempt.
   - `libcmu-mmui-nowatchdog.so` (`LD_PRELOAD`, activating strictly inside `svcjcimmui`) suppresses `UIA_SYSTEM_healthCheckTimer_cb`'s `exit(1)` reboot trigger if a software-rendered frame briefly exceeds 30 seconds.

5. **QEMU & Snapshot Performance**:
   - `vivante_queue` polls parked command rings at 200 Hz (5 ms) instead of 10 kHz (100 µs).
   - `functional_fb` transfers all 480 rows in one contiguous RCU RAM read per 30 Hz frame tick.
   - `functional_fb_console` fast-skips FNV hashing and `dpy_gfx_update()` when framebuffer pixels are unchanged.
   - **Live VM Snapshots (`VMStateDescription` + upstream ARM TCG migration fixes)**:
     - All custom CMU devices implement pointer-safe `VMStateDescription` migration.
     - Preserves `CP_REG_AA32_NS_MASK` (Secure banked CP15 registers) under `!kvm_enabled()` in `target/arm/helper.c`, and migrates `ucr2` + re-triggers `imx_update()` in `hw/char/imx_serial.c`.
     - Zero-copy snapshot initrd bypass avoids copying the 314 MiB initramfs on `--snapshot` resume, restoring the live 5-icon Home Screen in **`1.1–1.4s`**.
   - **Long `AF_UNIX` path safety (`cmu_sim/unix_sock.py`)**: Transparently connects via `/proc/self/fd/<dirfd>/<name>` and falls back to a short `/tmp/cmu-sim-<uid>/` control dir when deep CI workspace paths exceed Linux's 108-byte `sun_path` limit.
