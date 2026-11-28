# SPDX-License-Identifier: AGPL-3.0-or-later
"""Command-line interface for open-connect-sim (`cmu-sim`)."""

from __future__ import annotations

import argparse
import json
import os
import shutil
import subprocess
import sys
import time
import urllib.request
from pathlib import Path
from typing import Optional

from . import __version__
from .exec_client import ExecAgentClient
from .firmware import import_firmware, sha256_file
from .input_client import InputBridgeClient
from .paths import SimPaths, default_state_dir, repo_root
from .qmp import QmpClient
from .runner import RunConfig, SimulatorSession
from .viewer import start_viewer_server
from .vnc import capture_screenshot


def _download_verified(url: str, dst: Path, expected_sha256: str, timeout: float = 60.0) -> None:
    dst.parent.mkdir(parents=True, exist_ok=True)
    if dst.is_file():
        if sha256_file(dst) == expected_sha256:
            return
        dst.unlink()
    print(f"Downloading {dst.name} ...", flush=True)
    tmp = dst.with_suffix(dst.suffix + ".part")
    req = urllib.request.Request(url, headers={"User-Agent": f"open-connect-sim/{__version__}"})
    with urllib.request.urlopen(req, timeout=timeout) as resp, tmp.open("wb") as out_f:
        shutil.copyfileobj(resp, out_f, 1024 * 1024)
    got = sha256_file(tmp)
    if got != expected_sha256:
        tmp.unlink(missing_ok=True)
        raise RuntimeError(f"SHA-256 mismatch for {dst.name}: got {got}, expected {expected_sha256}")
    os.replace(tmp, dst)


def _session_meta(paths: SimPaths, name: str) -> dict:
    meta = paths.runs_dir / name / "session.json"
    if meta.is_file():
        try:
            return json.loads(meta.read_text())
        except Exception:
            pass
    return {}


def _control_dir(paths: SimPaths, name: str) -> Path:
    meta = _session_meta(paths, name)
    if meta.get("control_dir"):
        return Path(meta["control_dir"])
    return paths.runs_dir / name / "control"


def cmd_import(args: argparse.Namespace, paths: SimPaths) -> int:
    manifest = import_firmware(
        paths,
        rootfs_dir=Path(args.rootfs).resolve() if args.rootfs else None,
        initramfs_gz=Path(args.initramfs_gz).resolve() if args.initramfs_gz else None,
        kernel=Path(args.kernel).resolve(),
    )
    print(json.dumps(manifest, indent=2))
    return 0


def cmd_build_mesa(args: argparse.Namespace, paths: SimPaths) -> int:
    root = repo_root()
    mesa_dir = root / "mesa"
    guest_dir = root / "guest"
    lock = json.loads((mesa_dir / "sources.lock.json").read_text())
    work = paths.state_dir / "mesa"
    dl = work / "dl"
    dl.mkdir(parents=True, exist_ok=True)

    for rec in lock["sources"].values():
        _download_verified(rec["url"], dl / rec["filename"], rec["sha256"])

    rootfs = Path(args.rootfs).resolve()
    if not (rootfs / "usr/lib/libstdc++.so.6.0.14").is_file():
        raise FileNotFoundError(
            f"Expected CMU rootfs with usr/lib/libstdc++.so.6.0.14 at {rootfs}"
        )

    image = args.image or "open-connect-sim-mesa-builder:v1"
    subprocess.check_call(["docker", "build", "-t", image, str(mesa_dir)])
    subprocess.check_call(
        [
            "docker", "run", "--rm",
            "-u", f"{os.getuid()}:{os.getgid()}",
            "-v", f"{work}:/work",
            "-v", f"{rootfs}:/ro_rootfs:ro",
            "-v", f"{guest_dir}:/guest_src:ro",
            "-v", f"{mesa_dir}/patches:/mesa_patches:ro",
            "-v", f"{mesa_dir}/build_mesa_softpipe.sh:/build.sh:ro",
            image, "bash", "/build.sh",
        ]
    )
    print(f"Mesa Softpipe + guest helpers installed at {paths.mesa_stage}")
    return 0


def cmd_build_qemu(args: argparse.Namespace, paths: SimPaths) -> int:
    root = repo_root()
    qemu_dir = root / "qemu"
    lock = json.loads((qemu_dir / "sources.lock.json").read_text())
    work = paths.state_dir / "qemu-build"
    dl = work / "downloads"
    dl.mkdir(parents=True, exist_ok=True)

    for rec in lock["sources"].values():
        _download_verified(rec["url"], dl / rec["filename"], rec["sha256"])

    image = args.image or "open-connect-sim-qemu-builder:v1"
    subprocess.check_call(["docker", "build", "-t", image, str(qemu_dir)])
    out_dir = paths.state_dir / "qemu"
    out_dir.mkdir(parents=True, exist_ok=True)
    subprocess.check_call(
        [
            "docker", "run", "--rm",
            "-u", f"{os.getuid()}:{os.getgid()}",
            "-v", f"{work}:/work",
            "-v", f"{qemu_dir}:/plan:ro",
            "-v", f"{out_dir}:/out",
            image, "bash", "/plan/build_qemu.sh",
        ]
    )
    print(f"Built qemu-system-arm at {paths.qemu_bin}")
    return 0


def cmd_run(args: argparse.Namespace, paths: SimPaths) -> int:
    cfg = RunConfig(
        run_name=args.name,
        mod_dir=Path(args.mod_dir).resolve() if args.mod_dir else None,
        snapshot_in=Path(args.snapshot).resolve() if args.snapshot else None,
        snapshot_out=Path(args.save_snapshot).resolve() if args.save_snapshot else None,
        web_port=None if args.no_web else args.web_port,
        web_host=args.web_host,
        auto_agree=not args.no_auto_agree,
        cpus=args.cpus,
        ram_mb=args.ram_mb,
        opera_settle_sec=args.opera_settle_sec,
        docker_image=args.docker_image,
        timeout_sec=args.timeout,
        screenshot_out=Path(args.screenshot).resolve() if args.screenshot else None,
        verbose=args.verbose,
    )
    session = SimulatorSession(paths, cfg)
    return session.run_interactive()


def cmd_input(args: argparse.Namespace, paths: SimPaths) -> int:
    sock = args.socket or str(_control_dir(paths, args.name) / "input.sock")
    client = InputBridgeClient(sock)
    if args.action == "ping":
        ok = client.ping()
        print("PONG" if ok else "TIMEOUT")
        return 0 if ok else 1
    if args.action == "tap":
        if len(args.params) != 2:
            print("Usage: cmu-sim input tap <x> <y>", file=sys.stderr)
            return 2
        try:
            x, y = int(args.params[0]), int(args.params[1])
        except ValueError:
            print("tap coordinates must be integers", file=sys.stderr)
            return 2
        print(client.tap(x, y))
        return 0
    if args.action == "key":
        if len(args.params) != 1:
            print("Usage: cmu-sim input key <name|keycode>", file=sys.stderr)
            return 2
        print(client.key(args.params[0]))
        return 0
    if args.action == "raw":
        if not args.params:
            print("Usage: cmu-sim input raw <command...>", file=sys.stderr)
            return 2
        print(client.send_raw(" ".join(args.params)))
        return 0
    raise ValueError(f"Unsupported input action: {args.action}")


def cmd_exec(args: argparse.Namespace, paths: SimPaths) -> int:
    sock = args.socket or str(_control_dir(paths, args.name) / "exec.sock")
    client = ExecAgentClient(sock)
    command = " ".join(args.cmd)
    res = client.exec(command, timeout=args.timeout)
    if res.output:
        sys.stdout.write(res.output)
        if not res.output.endswith("\n"):
            sys.stdout.write("\n")
    return res.returncode


def cmd_push(args: argparse.Namespace, paths: SimPaths) -> int:
    sock = args.socket or str(_control_dir(paths, args.name) / "exec.sock")
    client = ExecAgentClient(sock)
    src = Path(args.src).resolve()
    if src.is_dir():
        n = client.push_dir(src, args.dst)
        print(f"Hot-pushed {n} files from {src} -> {args.dst}")
    elif src.is_file():
        dst = args.dst
        if dst.endswith("/"):
            dst = dst + src.name
        nbytes = client.push_file(src, dst)
        print(f"Hot-pushed {src} -> {dst} ({nbytes} bytes)")
    else:
        print(f"Source path not found: {src}", file=sys.stderr)
        return 2
    return 0


def cmd_pull(args: argparse.Namespace, paths: SimPaths) -> int:
    sock = args.socket or str(_control_dir(paths, args.name) / "exec.sock")
    client = ExecAgentClient(sock)
    data = client.read_bytes(args.src)
    dst = Path(args.dst).resolve()
    dst.parent.mkdir(parents=True, exist_ok=True)
    dst.write_bytes(data)
    print(f"Pulled {args.src} -> {dst} ({len(data)} bytes)")
    return 0


def cmd_screenshot(args: argparse.Namespace, paths: SimPaths) -> int:
    vnc = args.vnc or str(_control_dir(paths, args.name) / "vnc.sock")
    w, h, nz, dg = capture_screenshot(vnc, args.output)
    print(f"Saved {args.output} ({w}x{h} nonzero_rgb={nz} sha={dg})")
    return 0


def cmd_snapshot_save(args: argparse.Namespace, paths: SimPaths) -> int:
    ctrl = _control_dir(paths, args.name)
    qmp_sock = args.qmp or str(ctrl / "qmp.sock")
    out_path = Path(args.output).resolve()
    out_path.parent.mkdir(parents=True, exist_ok=True)
    meta = _session_meta(paths, args.name)
    if meta.get("docker_image") and not args.qmp:
        staging = ctrl / ".snapshot.tmp"
        staging.unlink(missing_ok=True)
        with QmpClient(qmp_sock, timeout=30.0) as qmp:
            info = qmp.save_snapshot_file("file:/control/.snapshot.tmp", wait_timeout=120.0)
        shutil.move(str(staging), str(out_path))
    else:
        with QmpClient(qmp_sock, timeout=30.0) as qmp:
            info = qmp.save_snapshot_file(f"file:{out_path}", wait_timeout=120.0)
    print(f"Snapshot saved to {out_path} ({out_path.stat().st_size / 1024 / 1024:.1f} MiB, status={info.get('status')})")
    return 0


def cmd_viewer(args: argparse.Namespace, paths: SimPaths) -> int:
    ctrl = _control_dir(paths, args.name)
    vnc = args.vnc or str(ctrl / "vnc.sock")
    inp = args.input_sock or str(ctrl / "input.sock")
    server, cache = start_viewer_server(vnc, inp, host=args.host, port=args.port)
    print(f"HTML5 viewer listening at http://{args.host}:{args.port}/ (Ctrl-C to stop)", flush=True)
    try:
        while True:
            time.sleep(1.0)
    except KeyboardInterrupt:
        pass
    finally:
        cache.stop()
        server.shutdown()
        server.server_close()
    return 0


def cmd_doctor(args: argparse.Namespace, paths: SimPaths) -> int:
    checks = {
        "state_dir": str(paths.state_dir),
        "firmware_base_cpio": paths.base_cpio.is_file(),
        "firmware_kernel": paths.kernel.is_file(),
        "mesa_swrast_dri": (paths.mesa_stage / "lib/dri/swrast_dri.so").is_file(),
        "guest_viv2d_fast": (paths.mesa_stage / "lib/libcmu-viv2d-fast.so").is_file(),
        "guest_mmui_nowatchdog": (paths.mesa_stage / "lib/libcmu-mmui-nowatchdog.so").is_file(),
        "guest_input_bridge": (paths.mesa_stage / "bin/cmu-input-bridge").is_file(),
        "guest_wait_opera": (paths.mesa_stage / "bin/cmu-wait-opera").is_file(),
        "guest_exec_agent": (paths.mesa_stage / "bin/cmu-exec-agent").is_file(),
        "qemu_system_arm": paths.qemu_bin.is_file(),
        "docker_available": shutil.which("docker") is not None,
    }
    print(json.dumps(checks, indent=2))
    if args.strict and not all(v for k, v in checks.items() if k != "state_dir"):
        return 1
    return 0


def build_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(
        prog="cmu-sim",
        description="open-connect-sim: BYO-firmware Mazda Connect CMU simulator",
    )
    p.add_argument("--version", action="version", version=f"%(prog)s {__version__}")
    p.add_argument("--state-dir", help="Cache/state directory (default: $CMU_SIM_HOME or ~/.cache/open-connect-sim)")
    sub = p.add_subparsers(dest="command", required=True)

    p_imp = sub.add_parser("import", help="Import user-supplied CMU firmware into local pruned initramfs cache")
    p_imp.add_argument("--rootfs", help="Path to extracted CMU rootfs directory")
    p_imp.add_argument("--initramfs-gz", help="Path to existing CMU initramfs.cpio.gz")
    p_imp.add_argument("--kernel", required=True, help="Path to CMU kernel zImage")

    p_bm = sub.add_parser("build-mesa", help="Cross-build Mesa 18.3.6 Softpipe + guest helpers via Docker")
    p_bm.add_argument("--rootfs", required=True, help="Path to user CMU rootfs (read-only ABI reference)")
    p_bm.add_argument("--image", help="Docker image tag")

    p_bq = sub.add_parser("build-qemu", help="Build custom CMU qemu-system-arm binary via Docker")
    p_bq.add_argument("--image", help="Docker image tag")

    p_run = sub.add_parser("run", help="Boot CMU simulator (cold boot or instant snapshot restore)")
    p_run.add_argument("--name", default="default", help="Session name under runs/")
    p_run.add_argument("--mod-dir", help="Host directory overlaid onto guest rootfs (e.g. open-connect app)")
    p_run.add_argument("--snapshot", help="Restore live VM snapshot file (~1-2s resume)")
    p_run.add_argument("--save-snapshot", help="Auto-save live VM snapshot once Home Screen is ready")
    p_run.add_argument("--web-port", type=int, default=8080, help="Built-in HTML5 viewer port (default: 8080)")
    p_run.add_argument("--web-host", default="127.0.0.1", help="HTML5 viewer bind address")
    p_run.add_argument("--no-web", action="store_true", help="Disable built-in HTML5 viewer (headless CI mode)")
    p_run.add_argument("--no-auto-agree", action="store_true", help="Do not auto-accept Disclaimer screen")
    p_run.add_argument("--cpus", type=int, default=2)
    p_run.add_argument("--ram-mb", type=int, default=2048)
    p_run.add_argument("--opera-settle-sec", type=int, default=2)
    p_run.add_argument("--docker-image", help="Run QEMU inside a Docker container image instead of directly on host")
    p_run.add_argument("--timeout", type=float, help="Auto-stop after N seconds (useful for CI)")
    p_run.add_argument("--screenshot", help="Save a PNG screenshot on snapshot restore/save")
    p_run.add_argument("-v", "--verbose", action="store_true")

    p_in = sub.add_parser("input", help="Send touchscreen or Commander Knob input to a running simulator")
    p_in.add_argument("--name", default="default")
    p_in.add_argument("--socket", help="Explicit input.sock path")
    p_in.add_argument("action", choices=["ping", "tap", "key", "raw"])
    p_in.add_argument("params", nargs="*")

    p_ex = sub.add_parser("exec", help="Execute a shell command inside a live running CMU simulator")
    p_ex.add_argument("--name", default="default")
    p_ex.add_argument("--socket", help="Explicit exec.sock path")
    p_ex.add_argument("--timeout", type=float, default=30.0)
    p_ex.add_argument("cmd", nargs="+", help="Shell command to execute inside guest")

    p_pu = sub.add_parser("push", help="Hot-push a local file or directory into a live running CMU simulator")
    p_pu.add_argument("--name", default="default")
    p_pu.add_argument("--socket", help="Explicit exec.sock path")
    p_pu.add_argument("src", help="Local file or directory path")
    p_pu.add_argument("dst", nargs="?", default="/", help="Guest destination path (default: / for directories)")

    p_pl = sub.add_parser("pull", help="Pull a file from a live running CMU simulator")
    p_pl.add_argument("--name", default="default")
    p_pl.add_argument("--socket", help="Explicit exec.sock path")
    p_pl.add_argument("src", help="Guest source file path")
    p_pl.add_argument("dst", help="Local destination file path")

    p_ss = sub.add_parser("screenshot", help="Capture 800x480 PNG screenshot from a running simulator")
    p_ss.add_argument("--name", default="default")
    p_ss.add_argument("--vnc", help="Explicit vnc.sock or host:port")
    p_ss.add_argument("output", help="Output PNG path")

    p_sn = sub.add_parser("snapshot-save", help="Save a live VM snapshot from a running simulator via QMP")
    p_sn.add_argument("--name", default="default")
    p_sn.add_argument("--qmp", help="Explicit qmp.sock path")
    p_sn.add_argument("output", help="Output snapshot path")

    p_vw = sub.add_parser("viewer", help="Attach standalone HTML5 viewer to an already-running simulator")
    p_vw.add_argument("--name", default="default")
    p_vw.add_argument("--vnc", help="Explicit vnc.sock")
    p_vw.add_argument("--input-sock", help="Explicit input.sock")
    p_vw.add_argument("--host", default="127.0.0.1")
    p_vw.add_argument("--port", type=int, default=8080)

    p_doc = sub.add_parser("doctor", help="Check installed simulator components and firmware cache")
    p_doc.add_argument("--strict", action="store_true", help="Exit 1 if any check is false")
    return p


def main(argv: Optional[list[str]] = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    state_dir = Path(args.state_dir).expanduser().resolve() if args.state_dir else default_state_dir()
    paths = SimPaths(state_dir)

    dispatch = {
        "import": cmd_import,
        "build-mesa": cmd_build_mesa,
        "build-qemu": cmd_build_qemu,
        "run": cmd_run,
        "input": cmd_input,
        "exec": cmd_exec,
        "push": cmd_push,
        "pull": cmd_pull,
        "screenshot": cmd_screenshot,
        "snapshot-save": cmd_snapshot_save,
        "viewer": cmd_viewer,
        "doctor": cmd_doctor,
    }
    return dispatch[args.command](args, paths)


if __name__ == "__main__":
    raise SystemExit(main())
