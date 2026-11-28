# open-connect-sim

Bring-your-own-firmware **Mazda Connect CMU** simulator running the real ARMv7 kernel, Wayland compositor, `jciMMUI`, and Opera HMI under `qemu-system-arm` — natively for fast development and CI, or client-side in WebAssembly.

Built for developing and testing [open-connect](https://github.com/aeharding/open-connect) on North American Mazda Connect **74.00.324 NA N** without physical bench hardware. No OEM binaries or firmware URLs are hosted here.

[Browser simulator](https://aeharding.github.io/open-connect-sim/) · [Architecture](docs/ARCHITECTURE.md) · [Performance](docs/PERFORMANCE.md) · [CI integration](docs/CI_INTEGRATION.md) · [Confidence matrix](docs/CONFIDENCE.md)

## Quick start (native CLI)

Build QEMU and the cross-compiled Mesa Softpipe + guest helpers once (via Docker), then import your local firmware dump:

```sh
./cmu-sim build-qemu
./cmu-sim build-mesa --rootfs /path/to/cmu-rootfs
./cmu-sim import --rootfs /path/to/cmu-rootfs --kernel /path/to/zImage
```

Boot once and save a live Home Screen snapshot (~62s cold boot), then resume in ~1.3s:

```sh
./cmu-sim run --save-snapshot homescreen.snap --web-port 8080
./cmu-sim run --snapshot homescreen.snap --web-port 8080
```

Hot-push files or run commands inside a running snapshot without rebooting:

```sh
./cmu-sim push ./my-mod /jci/gui/apps/_openconnect
./cmu-sim exec "ls -la /jci/gui/apps/_openconnect"
./cmu-sim input key cw
./cmu-sim screenshot out.png
```

## Integration testing (`SimHarness`)

```python
from cmu_sim.harness import SimHarness

with SimHarness.from_snapshot("homescreen.snap", failure_artifact_dir="artifacts") as cmu:
    cmu.push_dir("./my-mod", "/jci/gui/apps/_openconnect")
    sha0 = cmu.screen_hash()
    cmu.key("cw")
    cmu.wait_for_screen_change(sha0, timeout=10.0)
```

## Browser WebAssembly

The [GitHub Pages playground](https://aeharding.github.io/open-connect-sim/) runs `qemu-system-arm.wasm` entirely inside your browser with no backend server. Drop a Mazda Connect `.up` firmware package directly onto the page — the browser unpacks it locally, merges the open-source WebGL2 HostGL / Mesa overlay, caches it in IndexedDB, and boots in WebAssembly with direct WebGL2 GPU passthrough (`cmu-host-gl-v1`, falling back to Mesa Softpipe when WebGL2 is unavailable). Files never leave your device. See [docs/GITHUB_PAGES.md](docs/GITHUB_PAGES.md) for details (`qemu/build_qemu_wasm.sh`).

## Repository layout

| Path | Purpose |
| --- | --- |
| [cmu_sim/](cmu_sim/) | Python CLI, QEMU runner, QMP/VNC/exec clients, viewer, and `SimHarness` |
| [qemu/](qemu/) | Custom i.MX6 CMU board, device models, host-blit offload, and WASM build script |
| [mesa/](mesa/) | Mesa 18.3.6 Softpipe cross-build recipe and 2D/glyph fast-path patch |
| [guest/](guest/) | Guest helpers (`hostgl/` GLES2→WebGL2 shim, `cmu-input-bridge`, `cmu-exec-agent`, `cmu-wait-opera`, `cmu-viv2d-fast`, `cmu-fastmem`, `cmu-mmui-nowatchdog`) |
| [site/](site/) | Client-side WebAssembly simulator UI published to GitHub Pages |
| [tests/](tests/) | Host Python, C11/ASan, and guest PTY tests (`python3 -m unittest discover -s tests -v`) |
| [docs/](docs/) | Architecture, performance benchmarks, CI guide, and verification matrix |

## License

- Simulator CLI, orchestrator, viewer, `SimHarness`, guest helpers, Mesa recipe, tests, site, and docs: **AGPL-3.0-or-later** ([LICENSE](LICENSE))
- QEMU board/device models, patches, and WebAssembly QEMU build (`qemu/`): **GPL-2.0-or-later** ([qemu/LICENSE](qemu/LICENSE))

OEM firmware, credentials, and raw captures are never published in this repository.
