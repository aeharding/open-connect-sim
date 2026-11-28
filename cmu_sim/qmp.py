# SPDX-License-Identifier: AGPL-3.0-or-later
"""Minimal QEMU Machine Protocol (QMP) client for snapshot save/restore and lifecycle."""

from __future__ import annotations

import json
import socket
import time
from typing import Any


class QmpClient:
    """Line-delimited JSON QMP client over a UNIX domain socket."""

    def __init__(self, sock_path: str, timeout: float = 10.0) -> None:
        self.sock_path = sock_path
        self.timeout = timeout
        self.sock: socket.socket | None = None
        self._buf = bytearray()

    def connect(self) -> dict[str, Any]:
        s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        s.settimeout(self.timeout)
        s.connect(self.sock_path)
        self.sock = s
        greeting = self._read_msg()
        self.execute("qmp_capabilities")
        return greeting

    def _read_msg(self) -> dict[str, Any]:
        assert self.sock is not None
        while b"\n" not in self._buf:
            chunk = self.sock.recv(4096)
            if not chunk:
                raise EOFError("QMP socket closed")
            self._buf.extend(chunk)
        idx = self._buf.index(b"\n")
        line = bytes(self._buf[:idx])
        del self._buf[: idx + 1]
        return json.loads(line.decode("utf-8"))

    def execute(self, cmd: str, arguments: dict[str, Any] | None = None) -> Any:
        if self.sock is None:
            self.connect()
        assert self.sock is not None
        payload: dict[str, Any] = {"execute": cmd}
        if arguments:
            payload["arguments"] = arguments
        self.sock.sendall((json.dumps(payload) + "\n").encode("utf-8"))
        while True:
            msg = self._read_msg()
            if "return" in msg:
                return msg["return"]
            if "error" in msg:
                raise RuntimeError(f"QMP {cmd} failed: {msg['error']}")
            # Ignore async QMP events while waiting for command reply

    def save_snapshot_file(self, uri: str, wait_timeout: float = 60.0) -> dict[str, Any]:
        """Pause VM, migrate full RAM + device state to a file/exec URI, and resume."""
        self.execute("stop")
        try:
            self.execute("migrate-set-parameters", {"max-bandwidth": 4 * 1024 * 1024 * 1024})
        except Exception:
            pass
        self.execute("migrate", {"uri": uri})
        deadline = time.monotonic() + wait_timeout
        info: dict[str, Any] = {}
        while time.monotonic() < deadline:
            info = self.execute("query-migrate")
            status = info.get("status")
            if status == "completed":
                break
            if status in ("failed", "cancelled"):
                raise RuntimeError(f"Snapshot migration {status}: {info}")
            time.sleep(0.1)
        else:
            raise TimeoutError(f"Snapshot migration timed out: {info}")
        self.execute("cont")
        return info

    def close(self) -> None:
        if self.sock is not None:
            try:
                self.sock.close()
            finally:
                self.sock = None

    def __enter__(self) -> "QmpClient":
        self.connect()
        return self

    def __exit__(self, *exc) -> None:
        self.close()
