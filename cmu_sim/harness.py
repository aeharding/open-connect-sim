# SPDX-License-Identifier: AGPL-3.0-or-later
"""High-level Python integration test harness (`SimHarness`) for open-connect CI suites.

Example:
    with SimHarness.from_snapshot("homescreen.snap") as cmu:
        sha0 = cmu.screen_hash()
        cmu.key("cw")
        cmu.wait_for_screen_change(sha0, timeout=10.0)
        cmu.wait_for_log("Navigation", timeout=10.0)
        res = cmu.exec("ls /jci/gui/apps")
        assert res.returncode == 0
"""

from __future__ import annotations

import hashlib
import re
import tempfile
import threading
import time
from pathlib import Path
from typing import Optional

from .exec_client import ExecAgentClient, ExecResult
from .input_client import InputBridgeClient
from .native_user import NativeConfig, NativeControlClient, NativeSession
from .paths import SimPaths, default_state_dir
from .runner import RunConfig, SimulatorSession
from .usb import DEFAULT_USB_SLOT, UsbSlotState
from .vnc import VncClient, encode_png


class SimHarness:
    """Context-manager test driver wrapping a headless `SimulatorSession`."""

    def __init__(
        self,
        paths: SimPaths,
        cfg: RunConfig,
        *,
        failure_artifact_dir: Optional[Path] = None,
    ) -> None:
        self.paths = paths
        self.cfg = cfg
        self.failure_artifact_dir = failure_artifact_dir
        self.session = SimulatorSession(paths, cfg)
        self._input = InputBridgeClient(str(self.session.input_sock))
        self._exec = ExecAgentClient(str(self.session.exec_sock))
        self._log_lines: list[str] = []
        self._log_lock = threading.Lock()
        self._reader_thread: Optional[threading.Thread] = None
        self._stop_reader = threading.Event()
        self.resume_seconds: Optional[float] = None

    @classmethod
    def from_snapshot(
        cls,
        snapshot: str | Path,
        *,
        state_dir: Optional[str | Path] = None,
        run_name: str = "harness",
        cpus: int = 2,
        ram_mb: int = 2048,
        docker_image: Optional[str] = None,
        failure_artifact_dir: Optional[str | Path] = None,
    ) -> "SimHarness":
        st = Path(state_dir).expanduser().resolve() if state_dir else default_state_dir()
        cfg = RunConfig(
            run_name=run_name,
            snapshot_in=Path(snapshot).expanduser().resolve(),
            web_port=None,
            auto_agree=False,
            cpus=cpus,
            ram_mb=ram_mb,
            docker_image=docker_image,
        )
        art = Path(failure_artifact_dir).resolve() if failure_artifact_dir else None
        return cls(SimPaths(st), cfg, failure_artifact_dir=art)

    @classmethod
    def native(
        cls,
        *,
        mod_dir: Optional[str | Path] = None,
        mod_target: Optional[str] = None,
        usb_specs: tuple[str, ...] = (),
        usb_dir: Optional[str | Path] = None,
        state_dir: Optional[str | Path] = None,
        run_name: str = "harness-native",
        auto_agree: bool = True,
        headless: bool = True,
        writable_rootfs: bool = True,
        board_wcp: bool = False,
        verbose: bool = False,
        ready_timeout: float = 90.0,
        failure_artifact_dir: Optional[str | Path] = None,
    ) -> "NativeHarness":
        st = Path(state_dir).expanduser().resolve() if state_dir else default_state_dir()
        cfg = NativeConfig(
            run_name=run_name,
            mod_dir=Path(mod_dir).expanduser().resolve() if mod_dir else None,
            mod_target=mod_target,
            usb_specs=tuple(usb_specs),
            usb_dir=Path(usb_dir).expanduser().resolve() if usb_dir else None,
            auto_agree=auto_agree,
            headless=headless,
            writable_rootfs=writable_rootfs,
            board_wcp=board_wcp,
            verbose=verbose,
        )
        art = Path(failure_artifact_dir).resolve() if failure_artifact_dir else None
        return NativeHarness(SimPaths(st), cfg, ready_timeout=ready_timeout, failure_artifact_dir=art)

    def _read_uart_loop(self) -> None:
        assert self.session.proc is not None and self.session.proc.stdout is not None
        with self.session.uart_log.open("wb") as log_f:
            for raw in self.session.proc.stdout:
                log_f.write(raw)
                log_f.flush()
                line = raw.decode("utf-8", "replace").rstrip("\r\n")
                with self._log_lock:
                    self._log_lines.append(line)
                if self._stop_reader.is_set():
                    break

    def start(self, ready_timeout: float = 30.0) -> "SimHarness":
        self.session.start()
        try:
            self._reader_thread = threading.Thread(target=self._read_uart_loop, daemon=True)
            self._reader_thread.start()
            if self.cfg.snapshot_in is not None:
                self.resume_seconds = self.session.wait_running_from_snapshot(timeout=ready_timeout)
                deadline = time.monotonic() + ready_timeout
                while time.monotonic() < deadline:
                    if self._input.ping(timeout=1.5):
                        break
                    time.sleep(0.1)
                else:
                    raise TimeoutError("Timed out waiting for guest input bridge after snapshot restore")
            return self
        except Exception:
            self.stop()
            raise

    def stop(self) -> None:
        self._stop_reader.set()
        self.session.stop()
        if self._reader_thread is not None:
            self._reader_thread.join(timeout=3.0)

    def __enter__(self) -> "SimHarness":
        return self.start()

    def __exit__(self, exc_type, exc, tb) -> None:
        if exc_type is not None and self.failure_artifact_dir is not None:
            try:
                self.failure_artifact_dir.mkdir(parents=True, exist_ok=True)
            except Exception:
                pass
            try:
                self.screenshot(self.failure_artifact_dir / f"{self.cfg.run_name}-failure.png")
            except Exception:
                pass
            try:
                (self.failure_artifact_dir / f"{self.cfg.run_name}-uart.log").write_text(
                    "\n".join(self.logs()) + "\n"
                )
            except Exception:
                pass
        self.stop()

    def logs(self) -> list[str]:
        with self._log_lock:
            return list(self._log_lines)

    def wait_for_log(self, pattern: str, *, timeout: float = 15.0, regex: bool = False) -> str:
        rx = re.compile(pattern) if regex else None
        deadline = time.monotonic() + timeout
        scanned = 0
        while time.monotonic() < deadline:
            with self._log_lock:
                chunk = self._log_lines[scanned:]
                scanned = len(self._log_lines)
            for line in chunk:
                if (rx.search(line) is not None) if rx else (pattern in line):
                    return line
            time.sleep(0.05)
        raise TimeoutError(f"Timed out after {timeout}s waiting for guest log matching {pattern!r}")

    def ping_input(self) -> bool:
        return self._input.ping()

    def tap(self, x: int, y: int) -> str:
        return self._input.tap(x, y)

    def key(self, name: str) -> str:
        return self._input.key(name)

    def exec(self, command: str, *, timeout: float = 30.0) -> ExecResult:
        return self._exec.exec(command, timeout=timeout)

    def push_file(self, local_path: str | Path, guest_path: str) -> int:
        return self._exec.push_file(local_path, guest_path)

    def push_dir(self, local_dir: str | Path, guest_root: str = "/") -> int:
        return self._exec.push_dir(local_dir, guest_root)

    def insert_usb(
        self,
        source: Optional[str | Path] = None,
        *,
        slot: str = DEFAULT_USB_SLOT,
        preset: Optional[str] = None,
        label: Optional[str] = None,
    ) -> UsbSlotState:
        return self.session.insert_usb(source, slot=slot, preset=preset, label=label)

    def eject_usb(self, slot: str = DEFAULT_USB_SLOT) -> bool:
        return self.session.eject_usb(slot=slot)

    def usb_status(self) -> dict[str, UsbSlotState]:
        return self.session.usb_status()

    def grab_rgb(self) -> tuple[int, int, bytes]:
        with VncClient(str(self.session.vnc_sock), timeout=5.0) as vnc:
            return vnc.width, vnc.height, vnc.grab_rgb(incremental=False)

    def screen_hash(self) -> str:
        _, _, rgb = self.grab_rgb()
        return hashlib.sha256(rgb).hexdigest()[:16]

    def screenshot(self, out_png: str | Path) -> str:
        w, h, rgb = self.grab_rgb()
        Path(out_png).parent.mkdir(parents=True, exist_ok=True)
        Path(out_png).write_bytes(encode_png(w, h, rgb))
        return hashlib.sha256(rgb).hexdigest()[:16]

    def wait_for_screen_change(
        self, prev_hash: str, *, timeout: float = 15.0, poll_interval: float = 0.15
    ) -> str:
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            cur = self.screen_hash()
            if cur != prev_hash:
                return cur
            time.sleep(poll_interval)
        raise TimeoutError(f"Screen did not change from {prev_hash} within {timeout}s")

    def wait_for_screen_settle(
        self, *, quiet_sec: float = 1.5, timeout: float = 20.0, poll_interval: float = 0.2
    ) -> str:
        deadline = time.monotonic() + timeout
        last = self.screen_hash()
        stable_since = time.monotonic()
        while time.monotonic() < deadline:
            time.sleep(poll_interval)
            cur = self.screen_hash()
            if cur != last:
                last = cur
                stable_since = time.monotonic()
            elif (time.monotonic() - stable_since) >= quiet_sec:
                return last
        return last


class NativeHarness:
    """Context-manager integration test driver wrapping a fast native `NativeSession`."""

    def __init__(
        self,
        paths: SimPaths,
        cfg: NativeConfig,
        *,
        ready_timeout: float = 90.0,
        failure_artifact_dir: Optional[Path] = None,
    ) -> None:
        self.paths = paths
        self.cfg = cfg
        self.ready_timeout = float(ready_timeout)
        self.failure_artifact_dir = failure_artifact_dir
        self.session = NativeSession(paths, cfg)
        self._ctrl = NativeControlClient(self.session.ctrl_sock, timeout=5.0)

    def start(self, ready_timeout: Optional[float] = None) -> "NativeHarness":
        timeout = self.ready_timeout if ready_timeout is None else ready_timeout
        try:
            self.session.start(wait_home=True, home_timeout=timeout)
            return self
        except Exception:
            self.stop()
            raise

    def stop(self) -> None:
        self.session.stop()

    def reboot(
        self,
        *,
        ready_timeout: float = 90.0,
        keep_usb: bool = False,
        auto_agree: Optional[bool] = None,
        initial_acc: int = 1,
    ) -> "NativeHarness":
        self.session.reboot(
            wait_home=True,
            home_timeout=ready_timeout,
            keep_usb=keep_usb,
            auto_agree=auto_agree,
            initial_acc=initial_acc,
        )
        return self

    @property
    def disclaimer_seen(self) -> bool:
        return self.session.disclaimer_sec is not None

    def exec(self, command: str, *, timeout: float = 30.0) -> ExecResult:
        return self.session.exec(command, timeout=timeout)

    def push_file(self, local_path: str | Path, guest_path: str) -> int:
        return self.session.push_file(local_path, guest_path)

    def push_dir(self, local_dir: str | Path, guest_root: str = "/") -> int:
        return self.session.push_dir(local_dir, guest_root)

    def set_acc(self, value: int) -> None:
        self.session.set_acc(value)

    def trigger_usb_autoupdate(self, slot: str = DEFAULT_USB_SLOT, *, timeout: float = 30.0) -> ExecResult:
        return self.session.trigger_usb_autoupdate(slot=slot, timeout=timeout)

    def reboot_requested(self) -> bool:
        return self.session.reboot_requested()

    def wait_for_reboot_request(self, *, timeout: float = 15.0) -> bool:
        return self.session.wait_for_reboot_request(timeout=timeout)

    def __enter__(self) -> "NativeHarness":
        return self.start()

    def __exit__(self, exc_type, exc, tb) -> None:
        if exc_type is not None and self.failure_artifact_dir is not None:
            try:
                self.failure_artifact_dir.mkdir(parents=True, exist_ok=True)
            except Exception:
                pass
            try:
                self.screenshot(self.failure_artifact_dir / f"{self.cfg.run_name}-failure.png")
            except Exception:
                pass
            try:
                (self.failure_artifact_dir / f"{self.cfg.run_name}-native.log").write_text(
                    "\n".join(self.logs()) + "\n"
                )
            except Exception:
                pass
        self.stop()

    def logs(self) -> list[str]:
        return self.session.logs()

    def wait_for_log(self, pattern: str, *, timeout: float = 15.0, regex: bool = False) -> str:
        rx = re.compile(pattern) if regex else None
        deadline = time.monotonic() + timeout
        scanned = 0
        while time.monotonic() < deadline:
            all_lines = self.session.logs()
            chunk = all_lines[scanned:]
            scanned = len(all_lines)
            for line in chunk:
                if (rx.search(line) is not None) if rx else (pattern in line):
                    return line
            time.sleep(0.05)
        raise TimeoutError(f"Timed out after {timeout}s waiting for guest log matching {pattern!r}")

    def tap(self, x: int, y: int) -> str:
        return self._ctrl.tap(x, y)

    def key(self, name: str) -> str:
        return self._ctrl.key(name)

    def insert_usb(
        self,
        source: Optional[str | Path] = None,
        *,
        slot: str = DEFAULT_USB_SLOT,
        preset: Optional[str] = None,
        label: Optional[str] = None,
    ) -> UsbSlotState:
        return self.session.insert_usb(source, slot=slot, preset=preset, label=label)

    def eject_usb(self, slot: str = DEFAULT_USB_SLOT) -> bool:
        return self.session.eject_usb(slot=slot)

    def usb_status(self) -> dict[str, UsbSlotState]:
        return self.session.usb_status()

    def usb_path(self, slot: str = DEFAULT_USB_SLOT) -> Path:
        return self.session.usb_host_path(slot=slot)

    def screenshot(self, out_png: str | Path) -> str:
        out = Path(out_png).resolve()
        out.parent.mkdir(parents=True, exist_ok=True)
        rc = self._ctrl.screenshot(out)
        if rc != "OK":
            raise RuntimeError(f"Native screenshot failed: {rc}")
        return hashlib.sha256(out.read_bytes()).hexdigest()[:16]

    def screen_hash(self) -> str:
        with tempfile.TemporaryDirectory(prefix="cmu-hash-") as td:
            p = Path(td) / "frame.png"
            return self.screenshot(p)

    def wait_for_screen_change(
        self, prev_hash: str, *, timeout: float = 15.0, poll_interval: float = 0.15
    ) -> str:
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            cur = self.screen_hash()
            if cur != prev_hash:
                return cur
            time.sleep(poll_interval)
        raise TimeoutError(f"Screen did not change from {prev_hash} within {timeout}s")

    def wait_for_screen_settle(
        self, *, quiet_sec: float = 1.5, timeout: float = 20.0, poll_interval: float = 0.2
    ) -> str:
        deadline = time.monotonic() + timeout
        last = self.screen_hash()
        stable_since = time.monotonic()
        while time.monotonic() < deadline:
            time.sleep(poll_interval)
            cur = self.screen_hash()
            if cur != last:
                last = cur
                stable_since = time.monotonic()
            elif (time.monotonic() - stable_since) >= quiet_sec:
                return last
        return last
