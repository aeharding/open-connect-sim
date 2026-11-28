# SPDX-License-Identifier: AGPL-3.0-or-later
"""AF_UNIX socket helper immune to Linux's 108-byte sun_path limit."""

from __future__ import annotations

import os
import socket
import sys


def connect_unix(sock_path: str, timeout: float) -> socket.socket:
    """Connect to an AF_UNIX stream socket even if `sock_path` exceeds 104 bytes."""
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(timeout)
    raw = os.fsencode(sock_path)
    try:
        if len(raw) <= 104 or sys.platform != "linux":
            s.connect(sock_path)
            return s
        parent = os.path.dirname(sock_path) or "."
        base = os.path.basename(sock_path)
        dirfd = os.open(parent, getattr(os, "O_PATH", os.O_RDONLY) | os.O_DIRECTORY)
        try:
            s.connect(f"/proc/self/fd/{dirfd}/{base}")
        finally:
            os.close(dirfd)
        return s
    except Exception:
        s.close()
        raise
