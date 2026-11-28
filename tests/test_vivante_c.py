# SPDX-License-Identifier: AGPL-3.0-or-later
"""Runs C11 + ASan/UBSan host tests for the clean-room Vivante 2D command queue."""

from __future__ import annotations

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
VIV_DIR = ROOT / "qemu/overlay/hw/misc/cmu-vivante-control-v10"
TEST_DIR = ROOT / "tests/vivante_queue"


class VivanteQueueCTests(unittest.TestCase):
    def _compile_and_run(self, sources: list[Path], name: str) -> str:
        cc = shutil.which("cc") or shutil.which("gcc")
        if not cc:
            self.skipTest("No C compiler found on PATH")
        with tempfile.TemporaryDirectory(prefix=f"cmu-sim-{name}-") as tmp:
            exe = Path(tmp) / name
            cmd = [
                cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=address,undefined",
                f"-I{VIV_DIR}",
                *[str(s) for s in sources],
                "-o", str(exe),
            ]
            subprocess.check_call(cmd)
            res = subprocess.run([str(exe)], capture_output=True, text=True, check=True)
            return res.stdout.strip()

    def test_vivante_packet_c11_asan(self):
        out = self._compile_and_run(
            [VIV_DIR / "vivante_packet.c", TEST_DIR / "vivante_packet.test.c"],
            "vivante_packet_test",
        )
        self.assertIn("vivante_packet:", out)

    def test_vivante_queue_c11_asan(self):
        out = self._compile_and_run(
            [
                VIV_DIR / "vivante_packet.c",
                VIV_DIR / "vivante_queue.c",
                TEST_DIR / "vivante_queue.test.c",
            ],
            "vivante_queue_test",
        )
        self.assertIn("PASS", out)


if __name__ == "__main__":
    unittest.main()
