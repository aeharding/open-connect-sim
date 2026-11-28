# CI Integration Guide (e.g., `open-connect`)

`open-connect-sim` is designed to power automated end-to-end UI and behavioral integration tests for `open-connect` without checking any OEM firmware into git.

## Legal & Firmware Sourcing Best Practices

- **Never commit OEM firmware** (or links to OEM firmware downloads) into a public repository.
- Even if a manufacturer hosts firmware updates on a public URL, automated CI downloads from OEM servers can violate Terms of Service, break silently when URLs change, or risk IP blocking.
- **Recommended CI pattern:**
  1. Store your own legally obtained firmware archive (or pre-built base `initramfs` + `zImage`) in a **private** CI artifact bucket / private GitHub Release / self-hosted runner cache, accessed via a repository secret (`CMU_FIRMWARE_URL` + auth token).
  2. Cache the built `qemu-system-arm`, `mesa/stage`, and booted `homescreen.snap` snapshot keyed by firmware + simulator hash.
  3. On every PR, restore from the cached snapshot in **~2 seconds**, run your `open-connect` integration tests, capture failure screenshots as CI artifacts, and exit cleanly.

## Headless CI Workflow Example

### Mode A: Testing an Overlay (`--mod-dir`)

When testing changes to files inside `/jci/gui/` or custom guest daemons, pass `--mod-dir` pointing to your built overlay tree:

```bash
./cmu-sim run \
  --name ci-test \
  --mod-dir ./build/cmu-overlay \
  --no-web \
  --timeout 260 \
  --save-snapshot ./ci-homescreen.snap \
  --screenshot ./homescreen.png
```

### Mode B: Fast Snapshot Resume for Scripted UI Tests

Once a snapshot is saved, each test case can boot into a fresh, deterministic Mazda Connect Home Screen in ~2 seconds:

```bash
# Start simulator from snapshot in background
./cmu-sim run \
  --name test-case-1 \
  --snapshot ./ci-homescreen.snap \
  --no-web &
SIM_PID=$!

# Wait for input bridge
until ./cmu-sim input --name test-case-1 ping >/dev/null 2>&1; do sleep 0.2; done

# Drive UI via Commander Knob or touch
./cmu-sim input --name test-case-1 key cw
sleep 2
./cmu-sim screenshot --name test-case-1 after-cw.png

./cmu-sim input --name test-case-1 key select
sleep 3
./cmu-sim screenshot --name test-case-1 after-select.png

kill "$SIM_PID" && wait "$SIM_PID" || true
```

## Notes for GitHub Actions

- Standard GitHub-hosted Linux runners (`ubuntu-latest`) have 4 vCPUs and no nested KVM required — `open-connect-sim` uses multi-threaded QEMU TCG (`-accel tcg,thread=multi`).
- A self-hosted runner with fast single-core performance (or pre-cached `homescreen.snap`) keeps PR test suites well under 1 minute.
- Because `cmu-sim` runs completely offline (`--network none` in Docker mode), guest telemetry/network calls cannot leak to the internet.
