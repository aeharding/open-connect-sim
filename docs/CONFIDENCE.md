# Verification & Confidence Matrix

This document records honestly what is verified on live guest runs versus what is approximated or out of scope.

## Verified End-to-End

| Subsystem | Status | Details |
| :--- | :--- | :--- |
| ARMv7 i.MX6 Linux 3.0.35 kernel boot | Verified | Boots unmodified CMU `zImage` under `qemu-system-arm -M cmu150-ui-console-lab-v1` with dual-core TCG |
| Thermal & power state (`system_mazda_my14`) | Verified | `/proc/deferred_init` registers `thermal_zone0` (`temp=3`, `trip0=105`), keeping CMU in `SYSTEM_NormalState` |
| Vivante 2D queue (`galcore.ko`) | Verified | Handles `AQFlush`/`0x38xx` 2D commands, inline `WAIT`/`LINK`/`STALL`, and FE completion IRQs with zero GPU faults |
| Mesa 18.3.6 Softpipe GLES2/Wayland + integer 2D fast path | Verified | Strict ABI audit (`<= GLIBC_2.11`, `<= GLIBCXX_3.4.14`); renders Disclaimer & full 5-icon Home Screen cleanly |
| `wayland-viv-compositor` + IPU framebuffer | Verified | Renders full 800×480 BGRX frames to VNC and built-in HTML5 viewer |
| Real Mazda Connect HMI (`GuiFramework.js` + `jciMMUI`) | Verified | Bidirectional WebSocket handshake, live status bar & ticking clock, Disclaimer dialog (`WARNING! / I Agree`), full 5-icon Home Screen (Applications, Entertainment, Communication, Navigation, Settings) |
| Interactive touchscreen & Commander Knob (`cmu-input-bridge`) | Verified | Linux `/dev/uinput` (`sim-touch0` + `sim-kbd0`) over `/dev/ttymxc2`; verified Disclaimer tap + live Home Screen Commander Knob `cw` rotation (`Communication` → `Navigation` glow & label) |
| Live VM Snapshot save & restore | Verified | Full `VMStateDescription` on all custom CMU devices + upstream ARMv7 TCG CP15 & i.MX UART migration fixes; verified `1.7s` save and `1.06–1.84s` resume into live interactive 5-icon Home Screen |
| `--mod-dir` overlay & HTML5 Web Viewer | Verified | Verified end-to-end via `cmu-sim` CLI: `doctor`, `overlay.cpio` mod injection, live HTTP `/api/frame.png` + `/api/input`, `cmu-sim input ping`, and `cmu-sim screenshot` |

## Approximated / Not Modeled

- **3D Hardware GPU (`GC2000`)**: Software-rendered via Mesa Gallium Softpipe rather than emulated Vivante 3D shaders.
- **Audio / DSP / Radio / Bluetooth / Wi-Fi / CAN vehicle signals**: Pruned from the lean HMI `sm.conf` boot graph (only the 20 core HMI services run).
- **Physical NAND / FlashFX persistence**: Boots from a volatile RAM initramfs (`tmpfs` `/tmp` + volatile `/data`); resets cleanly on every boot unless snapshotted.
- **Real-time panel refresh timing**: Functional 30 Hz framebuffer capture rather than cycle-accurate LVDS/GMSL hardware timing.
- **Software-2D compositor blit mapping**: On stock `libwlxs-viv-output.so` (SHA-256 `36c5ea24...`), `cmu-sim import` applies a deterministic 7-word CPU-memory pointer offset patch to the user's local cached copy so software 2D blits use CPU-accessible memory instead of physical GPU handles.
