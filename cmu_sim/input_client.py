# SPDX-License-Identifier: AGPL-3.0-or-later
"""Host client for the guest cmu-input-bridge serial uinput bridge (/dev/ttymxc2)."""

from __future__ import annotations

import socket
from typing import Iterable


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
    """Line-oriented client talking to QEMU's `-serial unix:...` input socket."""

    def __init__(self, sock_path: str, timeout: float = 3.0) -> None:
        self.sock_path = sock_path
        self.timeout = timeout

    def send_raw(self, command: str) -> str:
        s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        s.settimeout(self.timeout)
        try:
            s.connect(self.sock_path)
            s.sendall((command.strip() + "\n").encode("ascii"))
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

    def ping(self) -> bool:
        return self.send_raw("ping") == "PONG"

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
