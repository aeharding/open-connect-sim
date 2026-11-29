# SPDX-License-Identifier: AGPL-3.0-or-later
"""Compile-check and host behavioral tests for clean-room guest C helpers."""

from __future__ import annotations

import base64
import os
import pty
import select
import shutil
import subprocess
import tempfile
import tty
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
GUEST_DIR = REPO_ROOT / "guest"


def _pty_roundtrip(master_fd: int, line: str, timeout: float = 5.0) -> str:
    os.write(master_fd, (line + "\n").encode("utf-8"))
    buf = bytearray()
    while b"\n" not in buf:
        r, _, _ = select.select([master_fd], [], [], timeout)
        if not r:
            raise TimeoutError(f"Timed out waiting for agent reply to {line[:32]!r}")
        chunk = os.read(master_fd, 8192)
        if not chunk:
            break
        buf.extend(chunk)
    return buf.decode("utf-8", "replace").strip()


@unittest.skipUnless(shutil.which("cc") or shutil.which("gcc"), "C compiler not available")
class GuestCHelperTests(unittest.TestCase):
    def test_guest_c_helpers_compile_strict_warnings(self):
        cc = shutil.which("gcc") or shutil.which("cc")
        assert cc is not None
        with tempfile.TemporaryDirectory(prefix="guest-c-test-") as tmp:
            td = Path(tmp)
            for name in ("cmu-input-bridge.c", "cmu-wait-opera.c", "cmu-exec-agent.c"):
                src = GUEST_DIR / name
                out = td / src.stem
                subprocess.check_call(
                    [cc, "-O2", "-Wall", "-Wextra", "-Werror", str(src), "-o", str(out)]
                )
                self.assertTrue(out.is_file())
            for so_src, extra in (
                ("cmu-mmui-nowatchdog.c", ["-fno-builtin-exit"]),
                ("cmu-viv2d-fast.c", ["-pthread"]),
                ("cmu-fastmem.c", ["-fno-builtin-memcpy", "-fno-builtin-memmove", "-fno-builtin-memset", "-fno-tree-loop-distribute-patterns"]),
            ):
                so_out = td / f"lib{Path(so_src).stem}.so"
                subprocess.check_call(
                    [
                        cc,
                        "-O2",
                        *extra,
                        "-Wall",
                        "-Wextra",
                        "-Werror",
                        "-shared",
                        "-fPIC",
                        str(GUEST_DIR / so_src),
                        "-ldl",
                        "-o",
                        str(so_out),
                    ]
                )
                self.assertTrue(so_out.is_file())

    def test_exec_agent_pty_behavioral_protocol(self):
        cc = shutil.which("gcc") or shutil.which("cc")
        assert cc is not None
        with tempfile.TemporaryDirectory(prefix="exec-agent-pty-") as tmp:
            td = Path(tmp)
            agent_bin = td / "cmu-exec-agent"
            subprocess.check_call(
                [cc, "-O2", "-Wall", "-Wextra", "-Werror", str(GUEST_DIR / "cmu-exec-agent.c"), "-o", str(agent_bin)]
            )
            master_fd, slave_fd = pty.openpty()
            tty.setraw(slave_fd)
            slave_name = os.ttyname(slave_fd)
            proc = subprocess.Popen(
                [str(agent_bin), slave_name],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )
            try:
                self.assertEqual(_pty_roundtrip(master_fd, "ping"), "PONG")

                # exec roundtrip
                b64_cmd = base64.b64encode(b"printf hello_agent").decode("ascii")
                resp = _pty_roundtrip(master_fd, f"exec {b64_cmd}")
                self.assertTrue(resp.startswith("OK 0 "))
                self.assertEqual(base64.b64decode(resp.split(" ", 2)[2]), b"hello_agent")

                # bad base64 rejected
                self.assertEqual(_pty_roundtrip(master_fd, "exec !!!not-b64!!!"), "ERR bad_b64")

                # write_start / write_chunk / write_end + read roundtrip
                dst = td / "nested/probe.bin"
                self.assertEqual(_pty_roundtrip(master_fd, f"write_start {dst} 644"), "OK")
                payload = b"open-connect-sim-payload\x00\x01\x02"
                b64_data = base64.b64encode(payload).decode("ascii")
                self.assertEqual(_pty_roundtrip(master_fd, f"write_chunk {b64_data}"), "OK")
                self.assertEqual(_pty_roundtrip(master_fd, "write_end"), f"OK {len(payload)}")
                self.assertEqual(dst.read_bytes(), payload)

                r_resp = _pty_roundtrip(master_fd, f"read {dst}")
                self.assertTrue(r_resp.startswith("OK "))
                self.assertEqual(base64.b64decode(r_resp[3:]), payload)

                # Pseudo-file /proc/version (st_size == 0) must still read non-empty bytes
                if Path("/proc/version").is_file():
                    p_resp = _pty_roundtrip(master_fd, "read /proc/version")
                    self.assertTrue(p_resp.startswith("OK "))
                    self.assertGreater(len(base64.b64decode(p_resp[3:])), 10)

                # Aborted write_chunk with bad b64 must clean up .cmu_tmp
                bad_dst = td / "bad.bin"
                self.assertEqual(_pty_roundtrip(master_fd, f"write_start {bad_dst} 644"), "OK")
                self.assertEqual(_pty_roundtrip(master_fd, "write_chunk @@@bad@@@"), "ERR bad_b64")
                self.assertFalse(Path(f"{bad_dst}.cmu_tmp").exists())

                # Oversized line (>= 65536) must return ERR line_too_long instead of truncating
                over = "A" * 66000
                self.assertEqual(_pty_roundtrip(master_fd, over), "ERR line_too_long")
                # Agent must remain synchronized after overflow
                self.assertEqual(_pty_roundtrip(master_fd, "ping"), "PONG")
            finally:
                proc.terminate()
                try:
                    proc.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait()
                os.close(master_fd)
                os.close(slave_fd)

    def test_exec_agent_unix_socket_survives_sigpipe(self) -> None:
        if not shutil.which("gcc"):
            self.skipTest("gcc not available")
        import socket as sock_mod
        import time

        with tempfile.TemporaryDirectory() as tmp:
            td = Path(tmp)
            agent_bin = td / "cmu-exec-agent"
            subprocess.check_call([
                "gcc", "-O2", "-Wall", "-Wextra", "-Werror",
                str(GUEST_DIR / "cmu-exec-agent.c"),
                "-o", str(agent_bin),
            ])
            sock_path = td / "exec.sock"
            proc = subprocess.Popen(
                [str(agent_bin), f"unix:{sock_path}"],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.PIPE,
            )
            try:
                deadline = time.monotonic() + 5.0
                while not sock_path.exists() and time.monotonic() < deadline:
                    time.sleep(0.05)
                self.assertTrue(sock_path.exists())

                # Connect, trigger a large reply, and immediately close before reading (forces SIGPIPE).
                s1 = sock_mod.socket(sock_mod.AF_UNIX, sock_mod.SOCK_STREAM)
                s1.connect(str(sock_path))
                cmd_b64 = base64.b64encode(b"head -c 65536 /dev/zero | tr '\\0' 'A'").decode("ascii")
                s1.sendall(f"exec {cmd_b64}\n".encode("ascii"))
                s1.close()
                time.sleep(0.25)
                self.assertIsNone(proc.poll(), "cmu-exec-agent died on SIGPIPE")

                # Subsequent client must still succeed cleanly.
                s2 = sock_mod.socket(sock_mod.AF_UNIX, sock_mod.SOCK_STREAM)
                s2.settimeout(5.0)
                s2.connect(str(sock_path))
                s2.sendall(b"ping\n")
                resp = s2.recv(64)
                s2.close()
                self.assertEqual(resp, b"PONG\n")
            finally:
                proc.terminate()
                try:
                    proc.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait()
                if proc.stderr:
                    proc.stderr.close()


if __name__ == "__main__":
    unittest.main()
