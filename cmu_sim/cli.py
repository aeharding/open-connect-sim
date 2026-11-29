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
from .native_user import NativeConfig, NativeControlClient, NativeSession, ensure_hostgl_native
from .paths import SimPaths, default_state_dir, repo_root
from .qmp import QmpClient
from .runner import RunConfig, SimulatorSession
from .up_extract import extract_up_firmware, import_rootfs_directory
from .usb import BUILTIN_USB_PRESETS, DEFAULT_USB_SLOT, UsbManager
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
    if args.up:
        manifest = extract_up_firmware(
            paths,
            Path(args.up).resolve(),
            password=args.password,
        )
        print(json.dumps(manifest, indent=2))
        return 0
    if args.rootfs and not args.kernel:
        manifest = import_rootfs_directory(paths, Path(args.rootfs).resolve())
        print(json.dumps(manifest, indent=2))
        return 0
    if not args.kernel:
        raise ValueError("Provide --up <firmware.up>, --rootfs <dir>, or --initramfs-gz <file> --kernel <zImage>")
    manifest = import_firmware(
        paths,
        rootfs_dir=Path(args.rootfs).resolve() if args.rootfs else None,
        initramfs_gz=Path(args.initramfs_gz).resolve() if args.initramfs_gz else None,
        kernel=Path(args.kernel).resolve(),
    )
    if args.rootfs:
        import_rootfs_directory(paths, Path(args.rootfs).resolve())
    print(json.dumps(manifest, indent=2))
    return 0


def _require_docker(purpose: str) -> None:
    if not shutil.which("docker"):
        raise RuntimeError(
            f"Docker is required for one-time {purpose} build, but `docker` was not found on PATH.\n"
            "Install Docker (e.g. `sudo apt install docker.io` and `sudo usermod -aG docker $USER`) "
            "and re-run. Once built, Docker is never needed at runtime."
        )


def cmd_build_mesa(args: argparse.Namespace, paths: SimPaths) -> int:
    _require_docker("ARMv7 guest helpers / Mesa")
    root = repo_root()
    mesa_dir = root / "mesa"
    guest_dir = root / "guest"
    helpers_only = bool(getattr(args, "helpers_only", False))
    work = paths.state_dir / "mesa"
    dl = work / "dl"
    dl.mkdir(parents=True, exist_ok=True)

    lock = json.loads((mesa_dir / "sources.lock.json").read_text())
    skip_keys = {"libdrm", "mesa"} if helpers_only else set()
    for name, rec in lock["sources"].items():
        if name in skip_keys:
            continue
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
            "-e", f"GUEST_HELPERS_ONLY={'1' if helpers_only else '0'}",
            "-v", f"{work}:/work",
            "-v", f"{rootfs}:/ro_rootfs:ro",
            "-v", f"{guest_dir}:/guest_src:ro",
            "-v", f"{mesa_dir}/patches:/mesa_patches:ro",
            "-v", f"{mesa_dir}/build_mesa_softpipe.sh:/build.sh:ro",
            image, "bash", "/build.sh",
        ]
    )
    if helpers_only:
        print(f"ARMv7 guest helpers installed at {paths.mesa_stage}")
    else:
        print(f"Mesa Softpipe + guest helpers installed at {paths.mesa_stage}")
    return 0


def cmd_build_qemu(args: argparse.Namespace, paths: SimPaths) -> int:
    _require_docker("QEMU")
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
            "-e", f"QEMU_USER_ONLY={'1' if getattr(args, 'user_only', False) else '0'}",
            "-v", f"{work}:/work",
            "-v", f"{qemu_dir}:/plan:ro",
            "-v", f"{out_dir}:/out",
            image, "bash", "/plan/build_qemu.sh",
        ]
    )
    if getattr(args, "user_only", False):
        print(f"Built static qemu-arm at {paths.qemu_user_bin}")
    else:
        print(f"Built qemu-arm ({paths.qemu_user_bin}) and qemu-system-arm ({paths.qemu_bin})")
    return 0


def cmd_build_hostgl(args: argparse.Namespace, paths: SimPaths) -> int:
    out = ensure_hostgl_native(paths, force=True)
    print(f"Built native GLES2 host renderer at {out}")
    return 0


def _guest_helpers_stale(paths: SimPaths) -> bool:
    compat_so = paths.mesa_stage / "lib" / "libcmu-user-compat.so"
    mmui_so = paths.mesa_stage / "lib" / "libcmu-mmui-nowatchdog.so"
    exec_bin = paths.mesa_stage / "bin" / "cmu-exec-agent"
    hostgl_so = paths.mesa_stage / "hostgl" / "libGLESv2.so.2"
    egl_so = paths.mesa_stage / "hostgl" / "libEGL.so.1"
    if not all(p.is_file() for p in (compat_so, mmui_so, exec_bin, hostgl_so, egl_so)):
        return True
    guest_dir = repo_root() / "guest"
    if not guest_dir.is_dir():
        return False
    checks = (
        (guest_dir / "cmu-user-compat.c", compat_so),
        (guest_dir / "cmu-mmui-nowatchdog.c", mmui_so),
        (guest_dir / "cmu-exec-agent.c", exec_bin),
        (guest_dir / "hostgl" / "libegl_hostgl.c", egl_so),
        (guest_dir / "hostgl" / "libgles2_hostgl.c", hostgl_so),
    )
    for src, dst in checks:
        if src.is_file() and src.stat().st_mtime > dst.stat().st_mtime:
            return True
    return False


def _native_ready(paths: SimPaths) -> bool:
    return (
        shutil.which("bwrap") is not None
        and paths.rootfs_dir.is_dir()
        and paths.qemu_user_bin.is_file()
        and (paths.mesa_stage / "lib" / "libcmu-user-compat.so").is_file()
    )


def cmd_run(args: argparse.Namespace, paths: SimPaths) -> int:
    firmware_arg = args.up or getattr(args, "firmware", None)
    if firmware_arg:
        fw_p = Path(firmware_arg).resolve()
        if fw_p.is_dir():
            if not paths.rootfs_dir.is_dir():
                print(f"Importing rootfs directory {fw_p} (one-time) ...", flush=True)
                import_rootfs_directory(paths, fw_p)
        else:
            need_extract = not paths.rootfs_dir.is_dir()
            if not need_extract and paths.firmware_manifest.is_file():
                try:
                    mf = json.loads(paths.firmware_manifest.read_text())
                    if mf.get("source_type") != "up" or mf.get("source_name") != fw_p.name:
                        need_extract = True
                except Exception:
                    need_extract = True
            if need_extract:
                print(f"Extracting {fw_p.name} into {paths.rootfs_dir} (one-time) ...", flush=True)
                extract_up_firmware(paths, fw_p, password=args.password)

    backend = args.backend
    if backend == "auto":
        if args.snapshot or args.save_snapshot or args.docker_image:
            backend = "qemu"
        elif _native_ready(paths) or paths.rootfs_dir.is_dir():
            backend = "native"
        elif paths.base_cpio.is_file() and paths.kernel.is_file():
            backend = "qemu"
        else:
            backend = "native"

    if backend == "native":
        # One-command auto-setup for humans: automatically build static qemu-arm
        # and guest helpers on first run if missing!
        if not paths.qemu_user_bin.is_file():
            print("First-time setup: building static qemu-arm (~30s) ...", flush=True)
            cmd_build_qemu(argparse.Namespace(image=None, user_only=True), paths)
        if _guest_helpers_stale(paths) and paths.rootfs_dir.is_dir():
            if shutil.which("docker"):
                print("Building/updating ARMv7 guest helpers (~15s) ...", flush=True)
                cmd_build_mesa(argparse.Namespace(rootfs=str(paths.rootfs_dir), image=None, helpers_only=True), paths)
            elif not (paths.mesa_stage / "lib" / "libcmu-user-compat.so").is_file():
                _require_docker("ARMv7 guest helpers")

        native_web_port = args.web_port if (not args.no_web and args.web_port is not None) else None
        ncfg = NativeConfig(
            run_name=args.name,
            mod_dir=Path(args.mod_dir).resolve() if args.mod_dir else None,
            mod_target=args.mod_target,
            usb_specs=tuple(args.usb or ()),
            usb_dir=Path(args.usb_dir).resolve() if args.usb_dir else None,
            web_port=native_web_port,
            web_host=args.web_host,
            auto_agree=not args.no_auto_agree,
            headless=args.headless or args.no_web,
            scale=args.scale,
            opera_settle_sec=args.opera_settle_sec,
            timeout_sec=args.timeout,
            screenshot_out=Path(args.screenshot).resolve() if args.screenshot else None,
            verbose=args.verbose,
        )
        return NativeSession(paths, ncfg).run_interactive()

    qemu_web_port = None if args.no_web else (8080 if args.web_port is None else args.web_port)
    cfg = RunConfig(
        run_name=args.name,
        mod_dir=Path(args.mod_dir).resolve() if args.mod_dir else None,
        usb_specs=tuple(args.usb or ()),
        usb_dir=Path(args.usb_dir).resolve() if args.usb_dir else None,
        snapshot_in=Path(args.snapshot).resolve() if args.snapshot else None,
        snapshot_out=Path(args.save_snapshot).resolve() if args.save_snapshot else None,
        web_port=qemu_web_port,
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
    meta = _session_meta(paths, args.name)
    ctrl_sock = Path(meta["ctrl_sock"]) if meta.get("ctrl_sock") else (_control_dir(paths, args.name) / "ctrl.sock")
    if not args.socket and meta.get("backend") == "native" and ctrl_sock.exists():
        ncli = NativeControlClient(ctrl_sock)
        if args.action == "ping":
            print(ncli.stats())
            return 0
        if args.action == "tap":
            if len(args.params) != 2:
                print("Usage: cmu-sim input tap <x> <y>", file=sys.stderr)
                return 2
            print(ncli.tap(int(args.params[0]), int(args.params[1])))
            return 0
        if args.action == "key":
            if len(args.params) != 1:
                print("Usage: cmu-sim input key <name|keycode>", file=sys.stderr)
                return 2
            print(ncli.key(args.params[0]))
            return 0
        if args.action == "raw":
            print(ncli.send(" ".join(args.params)))
            return 0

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


def _resolve_exec_sock(paths: SimPaths, name: str, explicit: Optional[str]) -> str:
    if explicit:
        return explicit
    meta = _session_meta(paths, name)
    if meta.get("exec_sock") and Path(meta["exec_sock"]).exists():
        return str(meta["exec_sock"])
    return str(_control_dir(paths, name) / "exec.sock")


def cmd_exec(args: argparse.Namespace, paths: SimPaths) -> int:
    sock = _resolve_exec_sock(paths, args.name, args.socket)
    client = ExecAgentClient(sock)
    command = " ".join(args.cmd)
    res = client.exec(command, timeout=args.timeout)
    if res.output:
        sys.stdout.write(res.output)
        if not res.output.endswith("\n"):
            sys.stdout.write("\n")
    return res.returncode


def cmd_push(args: argparse.Namespace, paths: SimPaths) -> int:
    sock = _resolve_exec_sock(paths, args.name, args.socket)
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
    sock = _resolve_exec_sock(paths, args.name, args.socket)
    client = ExecAgentClient(sock)
    data = client.read_bytes(args.src)
    dst = Path(args.dst).resolve()
    dst.parent.mkdir(parents=True, exist_ok=True)
    dst.write_bytes(data)
    print(f"Pulled {args.src} -> {dst} ({len(data)} bytes)")
    return 0


def cmd_screenshot(args: argparse.Namespace, paths: SimPaths) -> int:
    meta = _session_meta(paths, args.name)
    ctrl_sock = Path(meta["ctrl_sock"]) if meta.get("ctrl_sock") else (_control_dir(paths, args.name) / "ctrl.sock")
    if not args.vnc and meta.get("backend") == "native" and ctrl_sock.exists():
        rc = NativeControlClient(ctrl_sock).screenshot(args.output)
        out = Path(args.output)
        sz = out.stat().st_size if out.is_file() else 0
        print(f"Saved {args.output} ({sz} bytes, native={rc})")
        return 0 if rc == "OK" else 1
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


def cmd_usb(args: argparse.Namespace, paths: SimPaths) -> int:
    run_dir = paths.runs_dir / args.name
    meta = _session_meta(paths, args.name)
    if not meta:
        if (run_dir / "guest_tmp").is_dir():
            meta = {"backend": "native", "guest_tmp": str(run_dir / "guest_tmp"), "control_dir": str(run_dir / "control")}
        elif (run_dir / "control" / "exec.sock").exists():
            meta = {"backend": "qemu", "control_dir": str(run_dir / "control")}
        else:
            print(f"No active session found for --name {args.name!r} under {run_dir}", file=sys.stderr)
            return 1
    mgr = UsbManager.from_session_meta(run_dir, meta)

    if args.usb_action == "insert":
        source = args.source
        preset = args.preset
        if source is None and preset is None:
            preset = "empty"
        st = mgr.insert(source, slot=args.slot, preset=preset, label=args.label)
        print(json.dumps(st.to_dict(), indent=2))
        return 0
    if args.usb_action == "eject":
        if args.all:
            ejected = mgr.eject_all()
            print(json.dumps({"ejected": ejected}, indent=2))
            return 0
        was_present = mgr.eject(slot=args.slot)
        print(json.dumps({"slot": args.slot, "ejected": was_present}, indent=2))
        return 0
    if args.usb_action == "status":
        slots = {k: v.to_dict() for k, v in mgr.status().items()}
        print(json.dumps({"backend": mgr.backend, "slots": slots, "presets": mgr.presets()}, indent=2))
        return 0
    raise ValueError(f"Unsupported usb action: {args.usb_action}")


def cmd_viewer(args: argparse.Namespace, paths: SimPaths) -> int:
    run_dir = paths.runs_dir / args.name
    meta = _session_meta(paths, args.name)
    ctrl = _control_dir(paths, args.name)
    usb_mgr = None
    if meta:
        usb_dir = Path(args.usb_dir).resolve() if getattr(args, "usb_dir", None) else None
        usb_mgr = UsbManager.from_session_meta(run_dir, meta)
        if usb_dir is not None:
            usb_mgr.usb_dir = usb_dir

    ctrl_sock = Path(meta["ctrl_sock"]) if meta.get("ctrl_sock") else (ctrl / "ctrl.sock")
    if not args.vnc and meta.get("backend") == "native" and ctrl_sock.exists():
        server, cache = start_viewer_server(
            None,
            None,
            host=args.host,
            port=args.port,
            native_ctrl_sock=str(ctrl_sock),
            usb_manager=usb_mgr,
        )
    else:
        vnc = args.vnc or str(ctrl / "vnc.sock")
        inp = args.input_sock or str(ctrl / "input.sock")
        server, cache = start_viewer_server(
            vnc,
            inp,
            host=args.host,
            port=args.port,
            usb_manager=usb_mgr,
        )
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
        "bwrap_available": shutil.which("bwrap") is not None,
        "firmware_rootfs_native": paths.rootfs_dir.is_dir(),
        "qemu_arm_user": paths.qemu_user_bin.is_file(),
        "hostgl_native": paths.hostgl_bin.is_file(),
        "guest_user_compat": (paths.mesa_stage / "lib/libcmu-user-compat.so").is_file(),
        "guest_hostgl_gles2": (paths.mesa_stage / "hostgl/libGLESv2.so.2").is_file(),
        "guest_mmui_nowatchdog": (paths.mesa_stage / "lib/libcmu-mmui-nowatchdog.so").is_file(),
        "guest_wait_opera": (paths.mesa_stage / "bin/cmu-wait-opera").is_file(),
        "firmware_base_cpio": paths.base_cpio.is_file(),
        "firmware_kernel": paths.kernel.is_file(),
        "mesa_swrast_dri": (paths.mesa_stage / "lib/dri/swrast_dri.so").is_file(),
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

    p_imp = sub.add_parser("import", help="Import user-supplied CMU firmware (.up archive or rootfs directory)")
    p_imp.add_argument("--up", help="Path to Mazda Connect .up firmware update archive (recommended)")
    p_imp.add_argument("--password", help="Optional .up archive password override")
    p_imp.add_argument("--rootfs", help="Path to extracted CMU rootfs directory")
    p_imp.add_argument("--initramfs-gz", help="Path to existing CMU initramfs.cpio.gz")
    p_imp.add_argument("--kernel", help="Path to CMU kernel zImage (only required for full-system qemu backend)")

    p_bm = sub.add_parser("build-mesa", help="Cross-build Mesa 18.3.6 Softpipe + guest helpers via Docker")
    p_bm.add_argument("--rootfs", required=True, help="Path to user CMU rootfs (read-only ABI reference)")
    p_bm.add_argument("--image", help="Docker image tag")
    p_bm.add_argument("--helpers-only", action="store_true", help="Only build fast native ARMv7 guest helpers (~15s, skips Mesa Softpipe)")

    p_bq = sub.add_parser("build-qemu", help="Build custom static qemu-arm (user-mode) and qemu-system-arm via Docker")
    p_bq.add_argument("--image", help="Docker image tag")
    p_bq.add_argument("--user-only", action="store_true", help="Only build fast static qemu-arm for native mode")

    sub.add_parser("build-hostgl", help="Build native Linux GLES2/GL host renderer (host/cmu-hostgl-native.c)")

    p_run = sub.add_parser("run", help="Boot CMU simulator (one-command native Linux window by default)")
    p_run.add_argument("firmware", nargs="?", help="Optional Mazda Connect .up firmware file or rootfs dir (cached after first run)")
    p_run.add_argument("--name", default="default", help="Session name under runs/")
    p_run.add_argument("--up", help="Path to Mazda Connect .up firmware archive (alias for positional firmware arg)")
    p_run.add_argument("--password", help="Optional .up archive password override")
    p_run.add_argument("--backend", choices=["auto", "native", "qemu"], default="auto", help="Execution backend (default: auto -> native)")
    p_run.add_argument("--mod", "--mod-dir", dest="mod_dir", help="Host directory live-mounted into guest (rootfs tree or single app folder)")
    p_run.add_argument("--mod-target", help="Explicit guest mount path for --mod (e.g. /jci/gui/apps/_openconnect)")
    p_run.add_argument("--usb", action="append", metavar="[SLOT=]PATH|empty", help="Insert virtual USB drive at startup (e.g. --usb ./usb-dir or --usb sdb1=./other)")
    p_run.add_argument("--usb-dir", help="Host directory of USB fixtures exposed in the HTML5 viewer USB dropdown")
    p_run.add_argument("--headless", action="store_true", help="Run without opening a desktop window (offscreen EGL/GLX)")
    p_run.add_argument("--scale", type=float, default=1.0, help="Initial native window scale factor (default: 1.0)")
    p_run.add_argument("--snapshot", help="Restore live VM snapshot file (~1-2s resume, qemu backend)")
    p_run.add_argument("--save-snapshot", help="Auto-save live VM snapshot once Home Screen is ready (qemu backend)")
    p_run.add_argument("--web-port", type=int, default=None, help="Built-in HTML5 viewer + USB UI port (default: 8080 for qemu, off for native unless passed)")
    p_run.add_argument("--web-host", default="127.0.0.1", help="HTML5 viewer bind address")
    p_run.add_argument("--no-web", action="store_true", help="Disable HTML5 viewer / desktop window (headless CI mode)")
    p_run.add_argument("--no-auto-agree", action="store_true", help="Do not auto-accept Disclaimer screen")
    p_run.add_argument("--cpus", type=int, default=2)
    p_run.add_argument("--ram-mb", type=int, default=2048)
    p_run.add_argument("--opera-settle-sec", type=int, default=1)
    p_run.add_argument("--docker-image", help="Run full-system QEMU inside a Docker container image")
    p_run.add_argument("--timeout", type=float, help="Auto-stop after N seconds (useful for CI)")
    p_run.add_argument("--screenshot", help="Save a PNG screenshot once Home Screen is ready")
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

    p_usb = sub.add_parser("usb", help="Insert, eject, or inspect virtual USB flash drives (/tmp/mnt/sda1, /mnt/sda1)")
    p_usb.add_argument("--name", default="default", help="Session name under runs/")
    usb_sub = p_usb.add_subparsers(dest="usb_action", required=True)

    p_usb_in = usb_sub.add_parser("insert", help="Insert a host folder, file, or preset as a virtual USB drive")
    p_usb_in.add_argument("source", nargs="?", help="Host directory or file to stage onto the USB drive (omit for --preset empty)")
    p_usb_in.add_argument("--slot", default=DEFAULT_USB_SLOT, help="USB slot name (default: sda1; also sdb1)")
    p_usb_in.add_argument("--preset", choices=sorted(BUILTIN_USB_PRESETS), help="Built-in USB preset (e.g. empty)")
    p_usb_in.add_argument("--label", help="Optional display label for status/UI")

    p_usb_ej = usb_sub.add_parser("eject", help="Eject a virtual USB drive")
    p_usb_ej.add_argument("--slot", default=DEFAULT_USB_SLOT, help="USB slot name (default: sda1)")
    p_usb_ej.add_argument("--all", action="store_true", help="Eject all inserted USB slots")

    usb_sub.add_parser("status", help="Show inserted virtual USB drives as JSON")

    p_vw = sub.add_parser("viewer", help="Attach standalone HTML5 viewer + USB controls to an already-running simulator")
    p_vw.add_argument("--name", default="default")
    p_vw.add_argument("--vnc", help="Explicit vnc.sock")
    p_vw.add_argument("--input-sock", help="Explicit input.sock")
    p_vw.add_argument("--usb-dir", help="Host directory of USB fixtures for the USB dropdown")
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
        "build-hostgl": cmd_build_hostgl,
        "run": cmd_run,
        "input": cmd_input,
        "exec": cmd_exec,
        "push": cmd_push,
        "pull": cmd_pull,
        "screenshot": cmd_screenshot,
        "snapshot-save": cmd_snapshot_save,
        "usb": cmd_usb,
        "viewer": cmd_viewer,
        "doctor": cmd_doctor,
    }
    return dispatch[args.command](args, paths)


if __name__ == "__main__":
    raise SystemExit(main())
