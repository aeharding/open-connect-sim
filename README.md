# open-connect-sim

Bring-your-own-firmware **Mazda Connect CMU** simulator running the real unmodified OEM ARMv7 Wayland compositor (`wayland-viv-compositor`), `dbus`, `sm`, `jciMMUI`, and Opera HMI — **close to the metal on native Linux** (~12–16s cold boot, native GPU GLES2 window, zero kernel boot, zero root, zero browser), with full-system `qemu-system-arm` and browser WebAssembly backends also available.

Built for developing and testing [open-connect](https://github.com/aeharding/open-connect) on North American Mazda Connect **74.00.324 NA N** without physical bench hardware. No OEM binaries or firmware URLs are hosted here.

[Browser simulator](https://aeharding.github.io/open-connect-sim/) · [Architecture](docs/ARCHITECTURE.md) · [Performance](docs/PERFORMANCE.md) · [CI integration](docs/CI_INTEGRATION.md) · [Confidence matrix](docs/CONFIDENCE.md)

## Quick start (lightweight native Linux — one command)

On Pop!_OS / Ubuntu / Debian, install the two host prerequisites once:

```sh
sudo apt install bubblewrap gcc zlib1g-dev libsdl2-2.0-0
```

Then just pass your Mazda Connect `.up` firmware package to `./cmu-sim run` — first run automatically extracts the firmware and builds the lightweight native runtime once, and opens a native Wayland/COSMIC GPU window:

```sh
./cmu-sim run /path/to/cmu150_NA_74.00.324A_update.up
```

On every run after that (cached):

```sh
./cmu-sim run
# or live-mount your mod folder straight into /jci/gui/apps/_openconnect:
./cmu-sim run --mod ./my-mod --mod-target /jci/gui/apps/_openconnect --scale 1.5
```

- **Cold boot to Disclaimer:** ~12s (auto-accepted by default) → **5-icon Home Screen in ~15–16s**
- **Native window controls:** click/drag = touch, Arrows = tilt, Enter = select, Backspace = back, `M`/`N` or mouse wheel = Commander Knob CW/CCW, `H` = Home, `F12` = save PNG screenshot
- **Headless / CI screenshot:** `./cmu-sim run --headless --screenshot homescreen.png`
- **Live CLI input & capture:** `./cmu-sim input key cw`, `./cmu-sim input tap 400 415`, `./cmu-sim screenshot out.png`
- **Virtual USB drives (`/tmp/mnt/sda1` & `/mnt/sda1`):**
  ```sh
  ./cmu-sim run --usb ./my-usb --usb-dir ./usb-fixtures --web-port 8080
  ./cmu-sim usb insert ./my-usb               # hot-insert into sda1 (or --slot sdb1 / --preset empty)
  ./cmu-sim usb status                        # JSON status of mounted USB slots
  ./cmu-sim usb eject                         # eject sda1 (or --all)
  ```

## Full-system QEMU mode (`--backend qemu`)

If you also want full ARMv7 kernel emulation and instant VM snapshots (~1.3s resume):

```sh
./cmu-sim build-qemu
./cmu-sim import --rootfs /path/to/cmu-rootfs --kernel /path/to/zImage
./cmu-sim run --backend qemu --save-snapshot homescreen.snap --web-port 8080
./cmu-sim run --backend qemu --snapshot homescreen.snap --web-port 8080
```

Hot-push files or run commands inside a running full-system snapshot without rebooting:

```sh
./cmu-sim push ./my-mod /jci/gui/apps/_openconnect
./cmu-sim exec "ls -la /jci/gui/apps/_openconnect"
./cmu-sim input key cw
./cmu-sim screenshot out.png
```

## Integration testing (`SimHarness`)

```python
from cmu_sim.harness import SimHarness

# Fast native backend (~9-10s cold boot, live --mod + virtual USB):
with SimHarness.native(mod_dir="./my-mod", failure_artifact_dir="artifacts") as cmu:
    cmu.insert_usb("./test-usb")             # mounts at /tmp/mnt/sda1 & /mnt/sda1
    sha0 = cmu.screen_hash()
    cmu.tap(400, 240)
    cmu.wait_for_screen_change(sha0, timeout=10.0)
    cmu.eject_usb()

# Or full-system QEMU snapshot resume (~1.3s):
with SimHarness.from_snapshot("homescreen.snap", failure_artifact_dir="artifacts") as cmu:
    cmu.push_dir("./my-mod", "/jci/gui/apps/_openconnect")
    cmu.insert_usb("./test-usb")
    sha0 = cmu.screen_hash()
    cmu.key("cw")
    cmu.wait_for_screen_change(sha0, timeout=10.0)
```

## Browser WebAssembly

The [GitHub Pages playground](https://aeharding.github.io/open-connect-sim/) runs `qemu-system-arm.wasm` entirely inside your browser with no backend server. Drop a Mazda Connect `.up` firmware package directly onto the page — the browser unpacks it locally, merges the open-source WebGL2 HostGL / Mesa overlay, caches it in IndexedDB, and boots in WebAssembly with direct WebGL2 GPU passthrough (`cmu-host-gl-v1`, falling back to Mesa Softpipe when WebGL2 is unavailable). Files never leave your device. See [docs/GITHUB_PAGES.md](docs/GITHUB_PAGES.md) for details (`qemu/build_qemu_wasm.sh`).

## Repository layout

| Path | Purpose |
| --- | --- |
| [cmu_sim/](cmu_sim/) | Python CLI, lightweight native runner (`native_user.py`), `.up` extractor, QEMU runner, and `SimHarness` |
| [host/](host/) | Close-to-the-metal native C GLES2/GL host renderer & Wayland/SDL2/X11 window (`cmu-hostgl-native.c`) |
| [qemu/](qemu/) | Custom static `qemu-arm` self-exec patch, i.MX6 CMU board, device models, and WASM build script |
| [mesa/](mesa/) | Mesa 18.3.6 Softpipe cross-build recipe and 2D/glyph fast-path patch |
| [guest/](guest/) | Guest helpers (`cmu-user-compat.c` userns shim, `hostgl/` GLES2 passthrough, `cmu-input-bridge`, `cmu-exec-agent`, `cmu-wait-opera`, `cmu-viv2d-fast`, `cmu-fastmem`, `cmu-mmui-nowatchdog`) |
| [site/](site/) | Client-side WebAssembly simulator UI published to GitHub Pages |
| [tests/](tests/) | Host Python, C11/ASan, and guest PTY tests (`python3 -m unittest discover -s tests -v`) |
| [docs/](docs/) | Architecture, performance benchmarks, CI guide, and verification matrix |

## License

- Simulator CLI, orchestrator, viewer, `SimHarness`, guest helpers, Mesa recipe, tests, site, and docs: **AGPL-3.0-or-later** ([LICENSE](LICENSE))
- QEMU board/device models, patches, and WebAssembly QEMU build (`qemu/`): **GPL-2.0-or-later** ([qemu/LICENSE](qemu/LICENSE))

OEM firmware, credentials, and raw captures are never published in this repository.
