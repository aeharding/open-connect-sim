# Performance & Tuning

All measurements below were collected on an x86_64 Linux host (AMD Ryzen Embedded V1500B, 2.2 GHz) running 100% unmodified Mazda Connect 74.00.324A OEM ARMv7 userspace binaries.

## Lightweight Native Mode (`bwrap` + static `qemu-arm` + `cmu-hostgl-native`)

Zero kernel emulation, zero root, zero browser — runs OEM ARMv7 daemons directly on the host Linux kernel with full multi-core host scheduling and 1:1 native GLES2 GPU passthrough over a Unix domain socket (`/tmp/cmu-hostgl.sock`).

| Milestone / Action | Full-System QEMU (`-smp 2`) | **Lightweight Native** | Speedup vs. Full-System |
| :--- | :--- | :--- | :--- |
| D-Bus + Wayland compositor + Service Manager | 13.7s | **0.44s** | **31×** |
| First GPU frame from Opera | 32.6s | **3.5s** | **9.3×** |
| Opera WebSocket ready (`jciMMUI` port 2700) | 30.1s | **6.5–7.4s** | **~4.3×** |
| `SYSTEM_NormalState` reached | ~48s | **10.5s** | **4.6×** |
| Disclaimer dialog ready (`Dialog3Tmplt1`) | 52.5s | **12.1s** | **4.3×** |
| Full 5-icon Home Screen (`MainMenuTmplt1`) | 62.2s | **15.8s** (16.7s transition complete) | **3.9×** |
| Commander Knob `cw`/`ccw` smooth GPU animation | 0.29–0.40s | **< 0.1s (native GPU swaps)** | Native FPS |
| Live mod edit turnaround (`--mod-dir` bind-mount) | 0.67s (`cmu-sim push`) | **0.0s (instant host bind-mount)** | Instant |

## Full-System QEMU Mode (`qemu-system-arm -smp 2 -m 2048`)

| Milestone / Action | Initial Baseline | Current | Speedup |
| :--- | :--- | :--- | :--- |
| Kernel + mounts + Wayland + Service Manager | 18.5s | **13.7s** | 1.35× |
| Opera WebSocket handshake ready | 45.7s | **30.1s** | 1.52× |
| First full 800×480 HMI frame | 94.4s | **32.6s** | **2.9×** |
| Disclaimer dialog ready (`Dialog3Tmplt1`) | ~160s | **52.5s** | **3.0×** |
| Full 5-icon Home Screen (`MainMenuTmplt1`) | ~290–320s | **62.2s** | **~5×** |
| `wayland-viv-compositor` cumulative CPU | 171.1 CPU-s (92%) | **2.45 CPU-s** | **70×** |
| Commander Knob `cw`/`ccw` first paint | 5.5s | **0.29–0.40s** | **~14–19×** |
| Open Applications / Settings | 7.7s (Settings) | **3.8s / 5.5s** | 1.4× |
| Live VM snapshot save / restore | 3.98s / 1.8s | **2.80s / 1.1–1.4s** | Instant |
| Hot-push file into live snapshot (`cmu-sim push`) | *(cold reboot)* | **0.67s** | Instant |

## Key Optimizations

1. **Host-native 2D/quad/memory offload (`cmu-host-blit-v1` at `0x02290000`):** Stateless, lock-free single-write MMIO doorbell in QEMU executing `OP_FILL`, `OP_BLIT_2D`, `OP_QUAD_2D`, `OP_MEMCPY`, and `OP_MEMSET` directly on native host RAM (~20 GB/s vs. ~15 MB/s in ARMv7 TCG).
2. **Mesa Softpipe fast path (`mesa/patches/softpipe-2d-fastpath.patch`):** Intercepts both Opera's RGBA quad shader and 6-instruction DP4 glyph/mask shader (including 1-byte mask formats), skips `sp_alloc_tile()` / float-to-ubyte packing on clean frame flushes in `sp_tile_cache.c`, and offloads draws to `cmu-host-blit-v1` (with pure-integer ARM C fallback). Drops `swrast_dri.so` from 58% → 8% of Opera's running CPU.
3. **Wayland 2D & large-buffer offload (`guest/cmu-viv2d-fast.c`, `guest/cmu-fastmem.c`):** Replaces `libGAL-wl.so`'s CPU 2D blitter (70× compositor CPU drop) and offloads `>= 32 KiB` `memcpy`/`memmove`/`memset` calls in Opera.
4. **Boot graph & SM timing (`cmu_sim/overlay.py`):** Pruned 21-service `sm.conf` with uncompressed initramfs, `/tmp/lvds_service.pid`, and `cmu-audio-stub.sh` sequenced after `jciMMUI` (eliminating `system_mazda_my14`'s 120s startup timeout).
5. **Zero-copy snapshot restore & 30 FPS viewer (`cmu_sim/runner.py`, `cmu_sim/viewer.py`):** Bypasses copying the 314 MiB initramfs when restoring a snapshot and serves frames via `/api/frame.png?wait=1` zero-delay long-polling + `/api/stream`.

## Memory & SMP Tuning

- **`-smp 2 -m 2048`** is the fastest native configuration (`1131 MiB` available after the stock kernel's `~599 MiB` fixed DMA/IPU/GPU/VPU carveout).
- **`-m 1024`** (`449 MiB` available) also boots cleanly to the 5-icon Home Screen and fits inside Emscripten's 2 GiB browser `SharedArrayBuffer` limit.
- **`-m 768` / `-m 512`** cannot unpack the 314 MiB uncompressed initramfs alongside the 599 MiB kernel reservation.
- **`-smp 4`** is slower than `-smp 2` under ARMv7 MTTCG due to cross-vCPU contention.
