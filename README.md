# open-connect-sim

A fast, bring-your-own-firmware (BYO-firmware) **Mazda Connect CMU** simulator running the real ARMv7 Linux kernel, Wayland compositor, `jciMMUI`, and Opera HMI under native `qemu-system-arm` with:

- **Real Mazda Connect HMI** — unmodified `/jci/opera/opera`, `/jci/gui/index.html`, `jciMMUI`, and `wayland-viv-compositor` rendered via a cross-compiled Mesa 18.3.6 Gallium Softpipe GLES2/Wayland stack (with pure-integer 2D quad + glyph/mask fast paths and `sp_tile_cache` fast flush), `libcmu-viv2d-fast.so` (`70×` compositor CPU drop), `libcmu-fastmem.so` (`>=32 KiB` memory offload), and a stateless QEMU host-native 2D/quad accelerator (`cmu-host-blit-v1` at `0x02290000`), strictly targeting the CMU's `glibc 2.11` ABI.
- **Fast cold boot & ~1–2 second live VM snapshot resume** — boot from cold kernel to a settled 5-icon Mazda Connect Home Screen in **`62–99s`**, save a live QEMU VM snapshot (`~2.8s`), and resume straight into an interactive Home Screen in **`1.1–2.6 seconds`** (zero-copy initrd).
- **Real-time touchscreen + Mazda Commander Knob (`~0.29s` response)** — lightweight guest `uinput` bridge (`/dev/ttymxc2`) supporting `800×480` touch coordinates and Commander Knob controls (`cw`, `ccw`, `up`, `down`, `left`, `right`, `select`, `back`, `home`) with **`0.29–0.40s`** first-paint response on the Home Screen (**~19× faster** than baseline).
- **Live guest `exec`, `push`, `pull` & Python `SimHarness` CI SDK** — run shell commands inside a restored snapshot (`cmu-sim exec`), hot-push `open-connect` overlays in **`~0.7s`** without rebooting (`cmu-sim push`), and write clean end-to-end tests with [`cmu_sim/harness.py`](cmu_sim/harness.py).
- **30 FPS zero-dependency HTML5 cockpit (local + GitHub Pages)** — live 800×480 display with zero-delay `/api/frame.png?wait=1` long-polling + `/api/stream` multipart push, touch ripple feedback, on-screen Commander Knob, keyboard shortcuts, collapsible live HMI/UART console (`/api/logs`), and CORS/Private-Network-Access support for connecting directly from **[https://aeharding.github.io/open-connect-sim/](https://aeharding.github.io/open-connect-sim/)**.
- **Zero OEM code in this repository** — 100% clean-room simulator code, build recipes, and open-source patches. You supply your own legally obtained Mazda Connect firmware locally.

## Measured Performance (x86_64 Linux Host, `-smp 2 -m 2048` ARM TCG)

| Milestone / Action | Before Perf Loop | After Perf Loop | Speedup |
| :--- | :--- | :--- | :--- |
| Kernel + mounts + Wayland + Service Manager launched | 18.5s | **13.7s** | 1.35× |
| Opera WebSocket handshake ready | 45.7s | **30.1s** | 1.52× |
| First full 800×480 HMI frame | 94.4s | **32.6s** | **2.9×** |
| `Disclaimer` dialog ready (`Dialog3Tmplt1`) | ~160s | **52.5s** | **3.0×** |
| **Full 5-icon Home Screen (`MainMenuTmplt1` complete)** | **~290–320s** | **62.2s** | **~5×** |
| `wayland-viv-compositor` cumulative guest CPU | 171.1 CPU-s (92%) | **2.45 CPU-s** | **70×** |
| Live Commander Knob `cw`/`ccw` first paint on Home Screen | 5.5s | **0.29–0.40s** | **~14–19×** |
| **Live VM snapshot restore → running 5-icon Home Screen** | 1.1–1.8s | **1.1–2.6s** | Instant |
| Hot-push mod file into live restored snapshot (`cmu-sim push`) | *(cold reboot)* | **0.67s** | Instant |
| Open deep HMI apps (Applications / Settings) | 7.7s (Settings) | **3.8s / 5.5s** | Verified |

> **RAM & SMP tuning notes:** `-smp 2 -m 2048` is the fastest default (matching the i.MX6DL dual-core layout with `1131 MiB` available after the kernel's `~599 MiB` fixed DMA/IPU/GPU/VPU carveout). `-m 1024` (`449 MiB` available) also boots cleanly to the 5-icon Home Screen (`102.4s`), while `-m 768` / `-m 512` cannot unpack the `314 MiB` uncompressed initramfs alongside the `599 MiB` kernel reservation. `-smp 4` is slower than `-smp 2` under ARMv7 MTTCG due to cross-vCPU contention.

## Licensing

- **Simulator CLI, orchestrator, web viewer, `SimHarness`, guest bridges, Mesa recipe, tests, docs, static site:** [`AGPL-3.0-or-later`](LICENSE)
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

### 3. Boot (~62s) & Save a Live Home Screen Snapshot

```bash
./cmu-sim run \
  --save-snapshot ~/.cache/open-connect-sim/snapshots/homescreen.snap \
  --web-port 8080
```

Open `http://127.0.0.1:8080/` (or connect remotely from **[https://aeharding.github.io/open-connect-sim/](https://aeharding.github.io/open-connect-sim/)**) to interact with the live 800×480 Mazda Connect display.

### 4. Instant ~1.3-Second Resume + Live Hot-Push (Dev & `open-connect` CI)

```bash
# Restore live 5-icon Home Screen in ~1.3s
./cmu-sim run \
  --snapshot ~/.cache/open-connect-sim/snapshots/homescreen.snap \
  --web-port 8080

# Hot-push custom open-connect files directly into the running guest (~0.7s)
./cmu-sim push ./my-mod /jci/gui/apps/_openconnect
./cmu-sim exec "ls -la /jci/gui/apps/_openconnect"
./cmu-sim pull /tmp/smevents.txt ./smevents.txt
```

### 5. Scripted Input, Screenshots & Python `SimHarness`

```bash
./cmu-sim input ping
./cmu-sim input key cw
./cmu-sim input key select
./cmu-sim input tap 400 240
./cmu-sim screenshot out.png
```

```python
from cmu_sim.harness import SimHarness

with SimHarness.from_snapshot("homescreen.snap", failure_artifact_dir="artifacts") as cmu:
    cmu.push_dir("./my-mod", "/jci/gui/apps/_openconnect")
    sha0 = cmu.screen_hash()
    cmu.key("cw")
    cmu.wait_for_screen_change(sha0, timeout=10.0)
    res = cmu.exec("ls /jci/gui/apps/_openconnect")
    assert res.returncode == 0
```

### 6. Cold-Boot Mod Overlay (`--mod-dir`)

```bash
./cmu-sim run --mod-dir /path/to/my-overlay --web-port 8080
```

Files inside `--mod-dir` (for example `jci/gui/apps/_openconnect/...`) are layered cleanly into the runtime initramfs overlay before boot.

## Architecture & Docs

- [`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md) — Device models, Mesa Softpipe v2 fast path, `libcmu-viv2d-fast.so`, guest agents, and snapshot internals.
- [`docs/CI_INTEGRATION.md`](docs/CI_INTEGRATION.md) — Running `open-connect` integration tests with `SimHarness`, snapshot caching, and BYO firmware.
- [`docs/GITHUB_PAGES.md`](docs/GITHUB_PAGES.md) — Hosted Remote-Connect Cockpit on GitHub Pages and technical/GPLv2 roadmap for client-side WASM.
- [`docs/CONFIDENCE.md`](docs/CONFIDENCE.md) — Honest matrix of what is verified end-to-end vs. virtualized/approximated.

## Running Tests

```bash
python3 -m unittest discover -s tests -v
```
