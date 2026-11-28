# SPDX-License-Identifier: AGPL-3.0-or-later
"""QEMU simulator runner with cold boot, fast VM snapshot resume, and live control sockets."""

from __future__ import annotations

import os
import select
import shutil
import signal
import subprocess
import sys
import time
from dataclasses import dataclass
from pathlib import Path
from typing import Optional

from .input_client import InputBridgeClient
from .overlay import assemble_run_initrd
from .paths import SimPaths
from .qmp import QmpClient
from .viewer import start_viewer_server
from .vnc import capture_screenshot


KERNEL_CMDLINE = (
    "console=ttymxc1,115200 lpj=8495104 ldb=sin0 loglevel=3 quiet "
    "usbcore.authorized_default=0 panic=0 mxc_vpu_mempool.max_instances=3 "
    "rdinit=/cmu-sim-init"
)


@dataclass
class RunConfig:
    run_name: str = "default"
    mod_dir: Optional[Path] = None
    snapshot_in: Optional[Path] = None
    snapshot_out: Optional[Path] = None
    web_port: Optional[int] = 8080
    web_host: str = "127.0.0.1"
    auto_agree: bool = True
    cpus: int = 2
    ram_mb: int = 2048
    opera_settle_sec: int = 10
    docker_image: Optional[str] = None
    timeout_sec: Optional[float] = None
    screenshot_out: Optional[Path] = None
    verbose: bool = False


class SimulatorSession:
    """Manages a live QEMU CMU simulator instance and its control sockets."""

    def __init__(self, paths: SimPaths, cfg: RunConfig) -> None:
        self.paths = paths
        self.cfg = cfg
        self.run_dir = paths.runs_dir / cfg.run_name
        self.control_dir = self.run_dir / "control"
        self.vnc_sock = self.control_dir / "vnc.sock"
        self.input_sock = self.control_dir / "input.sock"
        self.qmp_sock = self.control_dir / "qmp.sock"
        self.cidfile = self.run_dir / "container.cid"
        self.uart_log = self.run_dir / "uart.log"
        self.proc: Optional[subprocess.Popen] = None

    def _prepare_dirs(self) -> Path:
        self.run_dir.mkdir(parents=True, exist_ok=True)
        self.control_dir.mkdir(parents=True, exist_ok=True)
        for p in (self.vnc_sock, self.input_sock, self.qmp_sock, self.cidfile):
            if p.exists():
                p.unlink()
        if self.cfg.snapshot_in is not None:
            # Snapshot restore still needs matching kernel/initrd args
            initrd = self.run_dir / "initramfs.cpio"
            if not initrd.is_file():
                initrd = assemble_run_initrd(
                    self.paths,
                    self.run_dir,
                    mod_dir=self.cfg.mod_dir,
                    opera_settle_sec=self.cfg.opera_settle_sec,
                )
            return initrd
        return assemble_run_initrd(
            self.paths,
            self.run_dir,
            mod_dir=self.cfg.mod_dir,
            opera_settle_sec=self.cfg.opera_settle_sec,
        )

    def _build_qemu_args(
        self,
        *,
        kernel_path: str,
        initrd_path: str,
        data_path: str,
        control_prefix: str,
        incoming_uri: Optional[str],
    ) -> list[str]:
        args = [
            "-no-user-config",
            "-nodefaults",
            "-M", "cmu150-ui-console-lab-v1",
            "-m", str(self.cfg.ram_mb),
            "-smp", str(self.cfg.cpus),
            "-accel", "tcg,thread=multi",
            "-display", "none",
            "-monitor", "none",
            "-serial", "null",
            "-serial", "stdio",
            "-serial", f"unix:{control_prefix}/input.sock,server=on,wait=off",
            "-nic", "none",
            "-kernel", kernel_path,
            "-initrd", initrd_path,
            "-append", KERNEL_CMDLINE,
            "-L", data_path,
            "-vnc", f"unix:{control_prefix}/vnc.sock",
            "-qmp", f"unix:{control_prefix}/qmp.sock,server=on,wait=off",
        ]
        if incoming_uri:
            args.extend(["-incoming", incoming_uri])
        return args

    def _build_cmd(self, initrd: Path) -> list[str]:
        qemu_bin = self.paths.qemu_bin
        if not qemu_bin.is_file():
            raise FileNotFoundError(
                f"qemu-system-arm not found at {qemu_bin}. "
                "Run `cmu-sim build-qemu` or set CMU_SIM_QEMU."
            )
        data_dir = self.paths.qemu_data_dir
        if not data_dir.is_dir():
            data_dir = qemu_bin.parent

        snap_in = self.cfg.snapshot_in.resolve() if self.cfg.snapshot_in else None
        if snap_in is not None and not snap_in.is_file():
            raise FileNotFoundError(f"Snapshot file not found: {snap_in}")

        if self.cfg.docker_image:
            cmd = [
                "docker", "run", "--rm", "--pull=never", "--init",
                "--network", "none", "--read-only",
                "--user", f"{os.getuid()}:{os.getgid()}",
                "--memory=4g", "--cpus=6",
                "--cidfile", str(self.cidfile),
                "--mount", f"type=bind,src={qemu_bin},dst=/native/qemu-system-arm,readonly",
                "--mount", f"type=bind,src={data_dir},dst=/native/data,readonly",
                "--mount", f"type=bind,src={self.paths.kernel},dst=/guest/kernel,readonly",
                "--mount", f"type=bind,src={initrd},dst=/guest/initrd,readonly",
                "--mount", f"type=bind,src={self.control_dir},dst=/control",
            ]
            incoming_uri = None
            if snap_in is not None:
                cmd.extend(["--mount", f"type=bind,src={snap_in},dst=/guest/snapshot.in,readonly"])
                incoming_uri = "file:/guest/snapshot.in"
            cmd.extend(["--entrypoint", "/native/qemu-system-arm", self.cfg.docker_image])
            cmd.extend(
                self._build_qemu_args(
                    kernel_path="/guest/kernel",
                    initrd_path="/guest/initrd",
                    data_path="/native/data",
                    control_prefix="/control",
                    incoming_uri=incoming_uri,
                )
            )
            return cmd

        incoming_uri = f"file:{snap_in}" if snap_in is not None else None
        return [str(qemu_bin)] + self._build_qemu_args(
            kernel_path=str(self.paths.kernel),
            initrd_path=str(initrd),
            data_path=str(data_dir),
            control_prefix=str(self.control_dir),
            incoming_uri=incoming_uri,
        )

    def start(self) -> None:
        initrd = self._prepare_dirs()
        cmd = self._build_cmd(initrd)
        self.proc = subprocess.Popen(
            cmd,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
        )

    def stop(self) -> None:
        if self.cfg.docker_image and self.cidfile.is_file():
            cid = self.cidfile.read_text().strip()
            if cid:
                subprocess.run(
                    ["docker", "stop", "-t", "2", cid],
                    stdout=subprocess.DEVNULL,
                    stderr=subprocess.DEVNULL,
                    check=False,
                )
            try:
                self.cidfile.unlink()
            except OSError:
                pass
        if self.proc is not None and self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait()
        self.proc = None

    def wait_running_from_snapshot(self, timeout: float = 30.0) -> float:
        t0 = time.monotonic()
        deadline = t0 + timeout
        while time.monotonic() < deadline:
            if self.qmp_sock.exists():
                try:
                    with QmpClient(str(self.qmp_sock), timeout=5.0) as qmp:
                        while time.monotonic() < deadline:
                            st = qmp.execute("query-status")
                            if st.get("status") != "inmigrate":
                                if not st.get("running"):
                                    qmp.execute("cont")
                                return time.monotonic() - t0
                            time.sleep(0.05)
                except Exception:
                    pass
            time.sleep(0.05)
        raise TimeoutError("Timed out waiting for VM snapshot restore")

    def save_snapshot(self, out_path: Path) -> Path:
        out_path = out_path.resolve()
        out_path.parent.mkdir(parents=True, exist_ok=True)
        # In Docker mode, write inside /control and move to destination on host
        if self.cfg.docker_image:
            staging = self.control_dir / ".snapshot.tmp"
            if staging.exists():
                staging.unlink()
            with QmpClient(str(self.qmp_sock), timeout=30.0) as qmp:
                qmp.save_snapshot_file("file:/control/.snapshot.tmp", wait_timeout=120.0)
            shutil.move(str(staging), str(out_path))
        else:
            with QmpClient(str(self.qmp_sock), timeout=30.0) as qmp:
                qmp.save_snapshot_file(f"file:{out_path}", wait_timeout=120.0)
        return out_path

    def run_interactive(self) -> int:
        self.start()
        assert self.proc is not None and self.proc.stdout is not None
        inp = InputBridgeClient(str(self.input_sock))
        viewer_server = None
        viewer_cache = None

        if self.cfg.web_port:
            viewer_server, viewer_cache = start_viewer_server(
                str(self.vnc_sock),
                str(self.input_sock),
                host=self.cfg.web_host,
                port=self.cfg.web_port,
            )
            print(
                f"[cmu-sim] HTML5 viewer: http://{self.cfg.web_host}:{self.cfg.web_port}/",
                flush=True,
            )
            print(
                f"[cmu-sim] Control sockets: {self.control_dir}",
                flush=True,
            )

        stop_requested = False

        def _sig(_signum, _frame):
            nonlocal stop_requested
            stop_requested = True

        old_int = signal.signal(signal.SIGINT, _sig)
        old_term = signal.signal(signal.SIGTERM, _sig)

        t0 = time.monotonic()
        disclaimer_ready = False
        agree_sent = False
        homescreen_recv_at: Optional[float] = None
        homescreen_done_at: Optional[float] = None
        last_frame_change_at: Optional[float] = None
        snapshot_saved = False

        try:
            if self.cfg.snapshot_in is not None:
                dt = self.wait_running_from_snapshot()
                print(f"[cmu-sim] Resumed from snapshot in {dt:.2f}s", flush=True)
                if self.cfg.screenshot_out:
                    time.sleep(0.5)
                    w, h, nz, dg = capture_screenshot(str(self.vnc_sock), self.cfg.screenshot_out)
                    print(
                        f"[cmu-sim] Saved screenshot {self.cfg.screenshot_out} ({w}x{h} nonzero={nz} sha={dg})",
                        flush=True,
                    )

            with self.uart_log.open("wb") as log_f:
                while not stop_requested:
                    now = time.monotonic()
                    el = now - t0
                    if self.cfg.timeout_sec is not None and el >= self.cfg.timeout_sec:
                        break

                    if (
                        self.cfg.snapshot_out is not None
                        and not snapshot_saved
                        and homescreen_done_at is not None
                        and (now - homescreen_done_at) >= 15.0
                        and (
                            last_frame_change_at is None
                            or (now - last_frame_change_at) >= 14.0
                            or (now - homescreen_done_at) >= 110.0
                        )
                    ):
                        ts = time.monotonic()
                        dest = self.save_snapshot(self.cfg.snapshot_out)
                        sz_mb = dest.stat().st_size / 1024 / 1024
                        print(
                            f"[cmu-sim] Saved snapshot to {dest} ({sz_mb:.1f} MiB in {time.monotonic()-ts:.2f}s)",
                            flush=True,
                        )
                        snapshot_saved = True
                        if self.cfg.screenshot_out:
                            capture_screenshot(str(self.vnc_sock), self.cfg.screenshot_out)
                        if self.cfg.web_port is None:
                            break

                    rlist, _, _ = select.select([self.proc.stdout], [], [], 0.5)
                    if not rlist:
                        if self.proc.poll() is not None:
                            break
                        continue
                    line = self.proc.stdout.readline()
                    if not line:
                        break
                    log_f.write(line)
                    log_f.flush()
                    s = line.decode("utf-8", "replace").strip()

                    if self.cfg.verbose or any(
                        k in s
                        for k in (
                            "CMU_SIM_BOOT",
                            "CMU_SIM_MMUI",
                            "CMU_LAB_OPERA",
                            "template transition complete",
                            "Recv ctxtChg:",
                        )
                    ):
                        print(f"[{el:6.1f}s] {s[:220]}", flush=True)

                    if "CMU_FFB_CONSOLE frame-changed" in s:
                        last_frame_change_at = time.monotonic()

                    if "template transition complete for Dialog3Tmplt1" in s:
                        disclaimer_ready = True

                    if (
                        self.cfg.auto_agree
                        and disclaimer_ready
                        and not agree_sent
                        and homescreen_recv_at is None
                        and "CMU_FFB_CONSOLE frame-changed" in s
                    ):
                        agree_sent = True
                        time.sleep(1.0)
                        resp = inp.tap(400, 415)
                        print(f"[{time.monotonic()-t0:6.1f}s] Auto-accepted Disclaimer ({resp})", flush=True)

                    if "Recv ctxtChg:HomeScreen" in s and homescreen_recv_at is None:
                        homescreen_recv_at = time.monotonic()
                    if (
                        homescreen_recv_at is not None
                        and homescreen_done_at is None
                        and (
                            "template transition complete for MainMenu" in s
                            or "template transition complete for HomeScreen" in s
                        )
                    ):
                        homescreen_done_at = time.monotonic()
                    if (
                        homescreen_recv_at is not None
                        and homescreen_done_at is None
                        and (time.monotonic() - homescreen_recv_at) > 55.0
                    ):
                        homescreen_done_at = time.monotonic()
        finally:
            signal.signal(signal.SIGINT, old_int)
            signal.signal(signal.SIGTERM, old_term)
            if viewer_cache is not None:
                viewer_cache.stop()
            if viewer_server is not None:
                viewer_server.shutdown()
            self.stop()
        return 0
