# CI Integration Guide (e.g., `open-connect`)

`open-connect-sim` is designed to power automated end-to-end UI and behavioral integration tests for `open-connect` without checking any OEM firmware into git.

## Legal & Firmware Sourcing Best Practices

- **Never commit OEM firmware** (or links to OEM firmware downloads) into a public repository.
- Even if a manufacturer hosts firmware updates on a public URL, automated CI downloads from OEM servers can violate Terms of Service, break silently when URLs change, or risk IP blocking.
- **Recommended CI pattern:**
  1. Store your own legally obtained firmware archive (or pre-built base `initramfs` + `zImage`) in a **private** CI artifact bucket / private GitHub Release / self-hosted runner cache, accessed via a repository secret (`CMU_FIRMWARE_URL` + auth token).
  2. Cache the built `qemu-system-arm`, `mesa/stage`, and booted `homescreen.snap` snapshot keyed by firmware + simulator hash.
  3. On every PR, restore from the cached snapshot in **~1.3 seconds**, hot-push your `open-connect` build via `SimHarness.push_dir()`, run UI assertions, capture failure PNG + UART artifacts, and exit cleanly.

## Mode A: Python `SimHarness` (Recommended for `open-connect` CI)

[`cmu_sim/harness.py`](../cmu_sim/harness.py) provides a context-manager SDK that restores a Home Screen snapshot in ~1.3s, hot-pushes files into the live guest in ~0.7s, drives Commander Knob / touch inputs, asserts VNC screen changes & guest logs, and automatically saves failure screenshots + UART logs on assertion failures:

```python
from cmu_sim.harness import SimHarness

with SimHarness.from_snapshot(
    "ci-homescreen.snap",
    failure_artifact_dir="ci-artifacts",
) as cmu:
    # Hot-push open-connect build into running guest (~0.7s, no reboot!)
    cmu.push_dir("./build/open-connect-overlay", "/jci/gui/apps/_openconnect")
    res = cmu.exec("test -f /jci/gui/apps/_openconnect/js/_openconnectApp.js")
    assert res.returncode == 0

    # Drive Mazda Commander Knob and verify live HMI repaint (~1s)
    sha0 = cmu.screen_hash()
    cmu.key("cw")
    sha1 = cmu.wait_for_screen_change(sha0, timeout=10.0)
    cmu.wait_for_screen_settle(quiet_sec=1.0, timeout=10.0)
    cmu.screenshot("ci-artifacts/after-cw.png")
```

## Mode B: Cold-Boot Overlay (`--mod-dir`)

When testing changes that must be present before `Opera` or `jciMMUI` start (for example boot scripts, modified `sm.conf` hooks, or pre-boot app registration):

```bash
./cmu-sim run \
  --name ci-cold \
  --mod-dir ./build/cmu-overlay \
  --no-web \
  --timeout 140 \
  --save-snapshot ./ci-homescreen.snap \
  --screenshot ./homescreen.png
```

Cold boot to settled 5-icon Home Screen + snapshot save completes in **~72–81 seconds** on a standard x86_64 Linux host (`62.2s` to `MainMenuTmplt1`).

## Mode C: CLI Snapshot Resume & Live Hot-Push

```bash
./cmu-sim run --name test-case-1 --snapshot ./ci-homescreen.snap --no-web &
SIM_PID=$!

until ./cmu-sim input --name test-case-1 ping >/dev/null 2>&1; do sleep 0.2; done

./cmu-sim push --name test-case-1 ./build/my-app /jci/gui/apps/_openconnect
./cmu-sim exec --name test-case-1 "ls -la /jci/gui/apps/_openconnect"
./cmu-sim input --name test-case-1 key cw
sleep 2
./cmu-sim screenshot --name test-case-1 after-cw.png

kill "$SIM_PID" && wait "$SIM_PID" || true
```

## Notes for GitHub Actions

- Standard GitHub-hosted Linux runners (`ubuntu-latest`) have 4 vCPUs and require no nested KVM — `open-connect-sim` uses multi-threaded QEMU TCG (`-accel tcg,thread=multi`, default `-smp 2 -m 2048`).
- `cmu-sim` automatically handles deep CI workspace paths (exceeding Linux's 108-byte `AF_UNIX` `sun_path` limit) via `/proc/self/fd` and short runtime control directories.
- Because `cmu-sim` runs completely offline (`--network none` in Docker mode), guest telemetry/network calls cannot leak to the internet.
- See [`docs/ci-workflow.example.yml`](ci-workflow.example.yml) for a drop-in GitHub Actions workflow template for host unit & C/ASan tests.
