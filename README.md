# open-connect-sim

A bring-your-own-firmware (BYO-firmware) **Mazda Connect CMU** simulator running the real ARMv7 Linux kernel, Wayland compositor, `jciMMUI`, and Opera HMI under native `qemu-system-arm` with:

- **Real Mazda Connect HMI** — unmodified `/jci/opera/opera`, `/jci/gui/index.html`, `jciMMUI`, and `wayland-viv-compositor` rendered via a cross-compiled Mesa 18.3.6 Gallium Softpipe GLES2/Wayland stack (with a custom pure-integer 2D textured-quad fast path) strictly targeting the CMU's `glibc 2.11` ABI.
- **~1–2 second live VM snapshot resume** — boot once, save a live QEMU VM snapshot at the full 5-icon Mazda Connect Home Screen (`~1.7s` save), and resume straight into an interactive Home Screen in **`1.1–1.9 seconds`** for rapid development and CI integration tests.
- **Interactive touchscreen + Mazda Commander Knob** — lightweight guest `uinput` bridge (`/dev/ttymxc2`) supporting click/drag touch coordinates (`800×480`) and Commander Knob controls (`cw`, `ccw`, `up`, `down`, `left`, `right`, `select`, `back`, `home`).
- **Built-in zero-dependency HTML5 web viewer** — live browser canvas with mouse touch, on-screen Commander Knob, keyboard shortcuts, and one-click PNG screenshots.
- **Mod overlay support (`--mod-dir`)** — inject `open-connect` or custom HMI apps/scripts into the guest rootfs cleanly without ever modifying your original firmware dump.
- **Zero OEM code in this repository** — 100% clean-room simulator code, build recipes, and open-source patches. You supply your own legally obtained Mazda Connect firmware locally.

## Measured Performance (x86_64 Linux Host, Dual-Core ARM TCG)

| Milestone | Measured Time |
| :--- | :--- |
| Kernel + mounts + Wayland + Service Manager launched | **18.5s** |
| Opera WebSocket handshake ready | **45.7s** |
| First rendered status bar / clock frame | **67.5s** |
| `IntroAnimation` → `Disclaimer` dialog (`WARNING! / I Agree`) | **99s → 160s** |
| Live VM snapshot save (`677 MiB`) | **1.7s** |
| **Live VM snapshot restore → running 5-icon Home Screen + live HTTP PNG** | **1.1–1.8s** |
| Live Commander Knob `cw` rotation on settled Home Screen | **~3.7s** |

## Licensing

- **Simulator CLI, orchestrator, web viewer, guest bridges, Mesa recipe, tests, docs:** [`AGPL-3.0-or-later`](LICENSE)
- **QEMU board/device models and upstream QEMU patches (`qemu/`):** [`GPL-2.0-or-later`](qemu/LICENSE) (matching QEMU's GPL-2.0 license; `qemu-system-arm` runs as a separate out-of-process binary controlled over UNIX sockets).

## Quick Start

### 1. Build QEMU & Mesa Softpipe (one-time, via Docker)

```bash
# Build the custom CMU qemu-system-arm binary (GPL-2.0)
./cmu-sim build-qemu

# Build Mesa 18.3.6 Softpipe + guest helpers against your extracted CMU rootfs ABI (read-only)
./cmu-sim build-mesa --rootfs /path/to/your/cmu-rootfs
```

### 2. Import Your Firmware (one-time, local cache only)

```bash
./cmu-sim import \
  --rootfs /path/to/your/cmu-rootfs \
  --kernel /path/to/your/zImage
```

This creates a pruned, uncompressed local initramfs cache under `~/.cache/open-connect-sim/` (or `$CMU_SIM_HOME`). Your original firmware directory is never modified.

### 3. Boot & Save a Live Home Screen Snapshot

```bash
./cmu-sim run \
  --save-snapshot ~/.cache/open-connect-sim/snapshots/homescreen.snap \
  --web-port 8080
```

Open `http://127.0.0.1:8080/` to watch the live 800×480 Mazda Connect display, click the touchscreen, or use the Mazda Commander Knob.

### 4. Instant ~2-Second Resume (for Dev & `open-connect` CI)

```bash
./cmu-sim run \
  --snapshot ~/.cache/open-connect-sim/snapshots/homescreen.snap \
  --web-port 8080
```

### 5. Scripted Input & Screenshots (Headless CI)

```bash
# Ping guest input bridge
./cmu-sim input ping

# Rotate Commander Knob clockwise, press Select, or tap touchscreen (x, y)
./cmu-sim input key cw
./cmu-sim input key select
./cmu-sim input tap 400 240

# Capture 800x480 PNG screenshot
./cmu-sim screenshot out.png
```

### 6. Overlay Custom Mods (`open-connect`)

```bash
./cmu-sim run --mod-dir /path/to/my-overlay --web-port 8080
```

Files inside `--mod-dir` (for example `jci/gui/apps/_openconnect/...`) are layered cleanly into the runtime initramfs overlay before boot.

## Architecture & Docs

- [`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md) — Device models, Mesa Softpipe stack, Wayland IVI setup, input bridge, and snapshot internals.
- [`docs/CI_INTEGRATION.md`](docs/CI_INTEGRATION.md) — Running `open-connect` integration tests with snapshot caching and BYO firmware.
- [`docs/CONFIDENCE.md`](docs/CONFIDENCE.md) — Honest matrix of what is hardware-faithful vs. virtualized/approximated.

## Running Tests

```bash
python3 -m unittest discover -s tests -v
```
