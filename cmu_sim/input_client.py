# SPDX-License-Identifier: AGPL-3.0-or-later
"""Host client for the guest cmu-input-bridge serial uinput bridge (/dev/ttymxc2)."""

from __future__ import annotations

import threading
from typing import Iterable

from .unix_sock import connect_unix


COMMANDER_KEYS = {
    "select": "enter",
    "enter": "enter",
    "up": "up",
    "down": "down",
    "left": "left",
    "right": "right",
    "back": "back",
    "backspace": "back",
    "cw": "cw",
    "ccw": "ccw",
    "home": "home",
    "esc": "esc",
}


class InputBridgeClient:
    """Thread-safe line-oriented client talking to QEMU's `-serial unix:...` input socket."""

    def __init__(self, sock_path: str, timeout: float = 3.0) -> None:
        self.sock_path = sock_path
        self.timeout = timeout
        self._lock = threading.Lock()

    def send_raw(self, command: str, timeout: float | None = None) -> str:
        clean = command.strip()
        if not clean or "\n" in clean or "\r" in clean:
            raise ValueError(f"Invalid single-line input command: {command!r}")
        with self._lock:
            s = connect_unix(self.sock_path, timeout if timeout is not None else self.timeout)
            try:
                s.sendall((clean + "\n").encode("ascii"))
                buf = bytearray()
                while len(buf) < 512:
                    chunk = s.recv(512 - len(buf))
                    if not chunk:
                        break
                    buf.extend(chunk)
                    if b"\n" in buf:
                        break
                return buf.decode("ascii", "replace").strip()
            finally:
                s.close()

    def ping(self, timeout: float | None = None) -> bool:
        try:
            return self.send_raw("ping", timeout=timeout) == "PONG"
        except OSError:
            return False

    def tap(self, x: int, y: int) -> str:
        x = max(0, min(799, int(x)))
        y = max(0, min(479, int(y)))
        return self.send_raw(f"tap {x} {y}")

    def down(self, x: int, y: int) -> str:
        x = max(0, min(799, int(x)))
        y = max(0, min(479, int(y)))
        return self.send_raw(f"down {x} {y}")

    def move(self, x: int, y: int) -> str:
        x = max(0, min(799, int(x)))
        y = max(0, min(479, int(y)))
        return self.send_raw(f"move {x} {y}")

    def up(self) -> str:
        return self.send_raw("up")

    def key(self, name: str) -> str:
        mapped = COMMANDER_KEYS.get(name.lower(), name.lower())
        return self.send_raw(f"key {mapped}")

    def sequence(self, commands: Iterable[str]) -> list[str]:
        return [self.send_raw(cmd) for cmd in commands]
