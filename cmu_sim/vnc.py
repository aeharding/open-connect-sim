# SPDX-License-Identifier: AGPL-3.0-or-later
"""Zero-dependency RFB 3.8 (VNC) client for QEMU UNIX/TCP display sockets."""

from __future__ import annotations

import hashlib
import socket
import struct
import zlib
from pathlib import Path
from typing import Tuple

from .unix_sock import connect_unix


def _recvn(sock: socket.socket, n: int) -> bytes:
    buf = bytearray()
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            raise EOFError("VNC connection closed")
        buf.extend(chunk)
    return bytes(buf)


class VncClient:
    """Persistent or one-shot RFB 3.8 client speaking Raw encoding over UNIX or TCP."""

    def __init__(self, target: str, timeout: float = 5.0) -> None:
        self.target = target
        self.timeout = timeout
        self.sock: socket.socket | None = None
        self.width = 0
        self.height = 0
        self._rgb = bytearray()

    def connect(self) -> Tuple[int, int]:
        is_tcp = False
        host, port = "", 0
        if self.target.startswith("tcp://"):
            hp = self.target[len("tcp://") :]
            host, port_s = hp.rsplit(":", 1)
            host = host.strip("[]") or "127.0.0.1"
            port = int(port_s)
            is_tcp = True
        elif ":" in self.target and "/" not in self.target:
            h, port_s = self.target.rsplit(":", 1)
            if port_s.isdigit():
                host = h.strip("[]") or "127.0.0.1"
                port = int(port_s)
                is_tcp = True

        if is_tcp:
            family = socket.AF_INET6 if ":" in host else socket.AF_INET
            s = socket.socket(family, socket.SOCK_STREAM)
            s.settimeout(self.timeout)
            s.connect((host, port))
        else:
            s = connect_unix(self.target, self.timeout)
        self.sock = s
        try:
            # ProtocolVersion handshake
            _recvn(s, 12)
            s.sendall(b"RFB 003.008\n")
            ntypes = _recvn(s, 1)[0]
            if ntypes == 0:
                rlen = struct.unpack(">I", _recvn(s, 4))[0]
                raise RuntimeError(f"VNC server refused connection: {_recvn(s, rlen)!r}")
            types = _recvn(s, ntypes)
            if 1 not in types:
                raise RuntimeError(f"VNC server does not offer None security (types={list(types)})")
            s.sendall(b"\x01")
            status = struct.unpack(">I", _recvn(s, 4))[0]
            if status != 0:
                raise RuntimeError(f"VNC security handshake failed: {status}")

            # ClientInit (shared=1)
            s.sendall(b"\x01")
            init = _recvn(s, 24)
            self.width, self.height = struct.unpack(">HH", init[:4])
            name_len = struct.unpack(">I", init[20:24])[0]
            _recvn(s, name_len)

            # Request 32-bit BGRX pixel format (little-endian) + Raw encoding (0)
            s.sendall(
                struct.pack(
                    ">BBBBBBBBHHHBBBxxx",
                    0,   # SetPixelFormat
                    0, 0, 0,
                    32,  # bits-per-pixel
                    24,  # depth
                    0,   # big-endian = false
                    1,   # true-color = true
                    255, 255, 255,  # max R, G, B
                    16, 8, 0,       # shift R, G, B (BGRX memory order)
                )
            )
            s.sendall(struct.pack(">BBHi", 2, 0, 1, 0))  # SetEncodings: Raw (0)
            self._rgb = bytearray(self.width * self.height * 3)
            return self.width, self.height
        except Exception:
            self.close()
            raise

    def grab_rgb(self, incremental: bool = False) -> bytes:
        if self.sock is None:
            self.connect()
        assert self.sock is not None
        s = self.sock
        w, h = self.width, self.height
        s.sendall(struct.pack(">BBHHHH", 3, 1 if incremental else 0, 0, 0, w, h))
        rgb = self._rgb
        while True:
            mtype = _recvn(s, 1)[0]
            if mtype == 0:  # FramebufferUpdate
                _recvn(s, 1)
                nrects = struct.unpack(">H", _recvn(s, 2))[0]
                for _ in range(nrects):
                    rx, ry, rw, rh, enc = struct.unpack(">HHHHi", _recvn(s, 12))
                    if enc != 0:
                        raise RuntimeError(f"Unexpected VNC encoding {enc}")
                    if rx + rw > w or ry + rh > h:
                        raise RuntimeError(f"VNC rect out of bounds: ({rx},{ry},{rw},{rh}) > ({w},{h})")
                    raw = _recvn(s, rw * rh * 4)
                    # Fast slice conversion from BGRX to RGB
                    mv = memoryview(raw)
                    if rx == 0 and rw == w:
                        dst_start = ry * w * 3
                        dst_end = (ry + rh) * w * 3
                        rgb[dst_start:dst_end:3] = mv[2::4]
                        rgb[dst_start + 1 : dst_end : 3] = mv[1::4]
                        rgb[dst_start + 2 : dst_end : 3] = mv[0::4]
                    else:
                        for row in range(rh):
                            src_row = mv[row * rw * 4 : (row + 1) * rw * 4]
                            d0 = ((ry + row) * w + rx) * 3
                            d1 = d0 + rw * 3
                            rgb[d0:d1:3] = src_row[2::4]
                            rgb[d0 + 1 : d1 : 3] = src_row[1::4]
                            rgb[d0 + 2 : d1 : 3] = src_row[0::4]
                break
            elif mtype == 1:  # SetColourMapEntries
                _recvn(s, 3)
                ncols = struct.unpack(">H", _recvn(s, 2))[0]
                _recvn(s, ncols * 6)
            elif mtype == 2:  # Bell
                pass
            elif mtype == 3:  # ServerCutText
                _recvn(s, 3)
                clen = struct.unpack(">I", _recvn(s, 4))[0]
                _recvn(s, clen)
            else:
                raise RuntimeError(f"Unknown VNC server message type {mtype}")
        return bytes(rgb)

    def grab_png(self, incremental: bool = False, compress_level: int = 3) -> bytes:
        rgb = self.grab_rgb(incremental=incremental)
        return encode_png(self.width, self.height, rgb, compress_level=compress_level)

    def close(self) -> None:
        if self.sock is not None:
            try:
                self.sock.close()
            finally:
                self.sock = None

    def __enter__(self) -> "VncClient":
        self.connect()
        return self

    def __exit__(self, *exc) -> None:
        self.close()


def _png_chunk(tag: bytes, data: bytes) -> bytes:
    return (
        struct.pack(">I", len(data))
        + tag
        + data
        + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)
    )


def encode_png(width: int, height: int, rgb: bytes, compress_level: int = 6) -> bytes:
    stride = width * 3
    raw_rows = b"".join(
        b"\x00" + rgb[y * stride : (y + 1) * stride] for y in range(height)
    )
    return (
        b"\x89PNG\r\n\x1a\n"
        + _png_chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0))
        + _png_chunk(b"IDAT", zlib.compress(raw_rows, compress_level))
        + _png_chunk(b"IEND", b"")
    )


def capture_screenshot(
    vnc_target: str, out_png: str | Path, timeout: float = 5.0
) -> Tuple[int, int, int, str]:
    """Capture one screenshot PNG from QEMU VNC socket.

    Returns (width, height, nonzero_rgb_bytes, sha256_prefix).
    """
    with VncClient(vnc_target, timeout=timeout) as client:
        rgb = client.grab_rgb(incremental=False)
        png = encode_png(client.width, client.height, rgb)
        Path(out_png).parent.mkdir(parents=True, exist_ok=True)
        Path(out_png).write_bytes(png)
        nonzero = len(rgb) - rgb.count(0)
        digest = hashlib.sha256(rgb).hexdigest()[:16]
        return client.width, client.height, nonzero, digest
