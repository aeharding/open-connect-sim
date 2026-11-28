# SPDX-License-Identifier: AGPL-3.0-or-later
"""Host client for the guest `cmu-exec-agent` over /control/exec.sock (UART3 / ttymxc3).

Supports executing commands inside a live CMU simulator (including ~1s restored snapshots),
hot-pushing individual files or entire mod directories, and reading guest files/logs.
"""

from __future__ import annotations

import base64
import os
import threading
import time
from dataclasses import dataclass
from pathlib import Path

from .unix_sock import connect_unix


@dataclass
class ExecResult:
    returncode: int
    output: str


class ExecAgentClient:
    """Thread-safe line-protocol client for `cmu-exec-agent` over UNIX socket."""

    def __init__(self, sock_path: str, timeout: float = 15.0) -> None:
        self.sock_path = sock_path
        self.timeout = timeout
        self._lock = threading.Lock()

    def _roundtrip(self, line: str, timeout: float | None = None) -> str:
        payload = (line.rstrip("\r\n") + "\n").encode("utf-8")
        with self._lock:
            s = connect_unix(self.sock_path, timeout if timeout is not None else self.timeout)
            try:
                # Pace writes so the 32-byte i.MX6 UART RX FIFO never overflows
                # under software TCG scheduling (even right after snapshot resume).
                if len(payload) <= 16:
                    s.sendall(payload)
                else:
                    for off in range(0, len(payload), 8):
                        s.sendall(payload[off : off + 8])
                        time.sleep(0.015)
                buf = bytearray()
                while b"\n" not in buf:
                    chunk = s.recv(8192)
                    if not chunk:
                        break
                    buf.extend(chunk)
                return buf.decode("utf-8", "replace").strip()
            finally:
                s.close()

    def ping(self, timeout: float = 3.0) -> bool:
        try:
            return self._roundtrip("ping", timeout=timeout) == "PONG"
        except OSError:
            return False

    def exec(self, command: str, timeout: float = 30.0) -> ExecResult:
        b64 = base64.b64encode(command.encode("utf-8")).decode("ascii")
        resp = self._roundtrip(f"exec {b64}", timeout=timeout)
        if not resp.startswith("OK "):
            raise RuntimeError(f"Guest exec failed: {resp}")
        parts = resp.split(" ", 2)
        if len(parts) < 2:
            raise RuntimeError(f"Malformed guest exec response: {resp}")
        rc = int(parts[1])
        out = base64.b64decode(parts[2]).decode("utf-8", "replace") if len(parts) == 3 and parts[2] else ""
        return ExecResult(returncode=rc, output=out)

    @staticmethod
    def _validate_guest_path(guest_path: str) -> str:
        if not guest_path or any(c in guest_path for c in (" ", "\t", "\r", "\n")):
            raise ValueError(f"Guest path cannot be empty or contain whitespace: {guest_path!r}")
        return guest_path

    def read_bytes(self, guest_path: str, timeout: float = 15.0) -> bytes:
        self._validate_guest_path(guest_path)
        resp = self._roundtrip(f"read {guest_path}", timeout=timeout)
        if not resp.startswith("OK"):
            raise RuntimeError(f"Guest read failed for {guest_path}: {resp}")
        b64 = resp[3:] if len(resp) > 3 else ""
        return base64.b64decode(b64) if b64 else b""

    def push_bytes(
        self,
        data: bytes,
        guest_path: str,
        *,
        mode: int = 0o644,
        chunk_size: int = 2048,
        timeout: float = 30.0,
    ) -> int:
        self._validate_guest_path(guest_path)
        resp = self._roundtrip(f"write_start {guest_path} {mode:o}", timeout=timeout)
        if resp != "OK":
            raise RuntimeError(f"write_start failed for {guest_path}: {resp}")
        for off in range(0, len(data), chunk_size):
            b64 = base64.b64encode(data[off : off + chunk_size]).decode("ascii")
            c_resp = self._roundtrip(f"write_chunk {b64}", timeout=timeout)
            if c_resp != "OK":
                raise RuntimeError(f"write_chunk failed at offset {off}: {c_resp}")
        end_resp = self._roundtrip("write_end", timeout=timeout)
        if not end_resp.startswith("OK "):
            raise RuntimeError(f"write_end failed for {guest_path}: {end_resp}")
        return int(end_resp.split(" ", 1)[1])

    def push_file(self, local_path: str | Path, guest_path: str) -> int:
        p = Path(local_path)
        mode = p.stat().st_mode & 0o777
        return self.push_bytes(p.read_bytes(), guest_path, mode=mode)

    def push_dir(self, local_dir: str | Path, guest_root: str = "/") -> int:
        """Recursively hot-push a host overlay directory into a live guest."""
        root = Path(local_dir).resolve()
        if not root.is_dir():
            raise FileNotFoundError(f"Local directory not found: {root}")
        count = 0
        for p in sorted(root.rglob("*")):
            if not p.is_file() or p.is_symlink():
                continue
            rel = p.relative_to(root).as_posix()
            dst = os.path.normpath(os.path.join(guest_root, rel))
            self.push_file(p, dst)
            count += 1
        return count
