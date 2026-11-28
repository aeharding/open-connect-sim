# SPDX-License-Identifier: AGPL-3.0-or-later
"""Host unit tests for open-connect-sim (VNC, input bridge, QMP, overlay, viewer, firmware derivation)."""

from __future__ import annotations

import hashlib
import json
import os
import socket
import struct
import tempfile
import threading
import unittest
import urllib.request
from pathlib import Path

from cmu_sim.firmware import (
    WLXS_KNOWN_ORIGINAL_SHA256,
    WLXS_KNOWN_ORIGINAL_SIZE,
    derive_wlxs_cpu2d,
)
from cmu_sim.input_client import InputBridgeClient
from cmu_sim.overlay import build_lean_sm_conf, patch_compositor_conf
from cmu_sim.qmp import QmpClient
from cmu_sim.viewer import start_viewer_server
from cmu_sim.vnc import VncClient, encode_png


SAMPLE_SM_CONF = """<?xml version="1.0" encoding="UTF-8"?>
<sm_config>
  <sm_server watchdog_enable="true"/>
  <services ping_timeout="15000" start_timeout="45000" reset_board="yes">
    <service type="process" name="dbus_hmi" external="True"/>
    <service type="process" name="dbus_service" external="True"/>
    <service type="process" name="lvds_service" external="True"/>
    <service type="process" name="vim_app" external="True"/>
    <service type="process" name="tranlogo" path="/jci/tranlogo/tranlogo" autorun="yes"/>
    <service type="process" name="Opera" path="/jci/opera/opera" autorun="yes">
      <dependency type="service" value="jciVideoctrl"/>
    </service>
    <service type="process" name="jciBLMSettings" path="/jci/blm" autorun="yes">
      <dependency type="service" value="audio_config"/>
      <dependency type="service" value="dbus_hmi"/>
    </service>
    <service type="process" name="jciMMUI" path="/jci/mmui/jciMMUI" autorun="yes">
      <dependency type="service" value="jciRadio"/>
      <dependency type="service" value="jciBLMSettings"/>
    </service>
    <service type="process" name="jciRadio" path="/jci/radio" autorun="yes"/>
    <service type="process" name="jciVideoctrl" path="/jci/videoctrl" autorun="yes"/>
    <service type="process" name="audio_config" path="/jci/audio" autorun="yes"/>
  </services>
</sm_config>
"""


def _start_mock_vnc_server(sock_path: Path, width: int = 8, height: int = 4):
    srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    srv.bind(str(sock_path))
    srv.listen(4)
    stop = threading.Event()

    # BGRX solid blue-ish gradient
    raw = bytearray()
    for y in range(height):
        for x in range(width):
            raw.extend([10 + x, 20 + y, 30, 0])

    def handle():
        srv.settimeout(0.2)
        while not stop.is_set():
            try:
                conn, _ = srv.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            try:
                conn.sendall(b"RFB 003.008\n")
                conn.recv(12)
                conn.sendall(b"\x01\x01")
                conn.recv(1)
                conn.sendall(struct.pack(">I", 0))
                conn.recv(1)
                conn.sendall(struct.pack(">HH", width, height) + b"\x00" * 16 + struct.pack(">I", 3) + b"sim")
                while not stop.is_set():
                    hdr = conn.recv(1)
                    if not hdr:
                        break
                    if hdr[0] == 0:
                        conn.recv(19)
                    elif hdr[0] == 2:
                        conn.recv(1)
                        n = struct.unpack(">H", conn.recv(2))[0]
                        conn.recv(n * 4)
                    elif hdr[0] == 3:
                        conn.recv(9)
                        conn.sendall(
                            struct.pack(">BBH", 0, 0, 1)
                            + struct.pack(">HHHHi", 0, 0, width, height, 0)
                            + bytes(raw)
                        )
            except OSError:
                pass
            finally:
                conn.close()
        srv.close()

    t = threading.Thread(target=handle, daemon=True)
    t.start()
    return stop, t


def _start_mock_input_server(sock_path: Path):
    srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    srv.bind(str(sock_path))
    srv.listen(4)
    stop = threading.Event()
    received: list[str] = []

    def handle():
        srv.settimeout(0.2)
        while not stop.is_set():
            try:
                conn, _ = srv.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            try:
                line = conn.recv(256).decode("ascii").strip()
                received.append(line)
                if line == "ping":
                    # Intentionally split reply across two sends to test line buffering
                    conn.sendall(b"PON")
                    conn.sendall(b"G\n")
                else:
                    conn.sendall(f"OK {line}\n".encode("ascii"))
            finally:
                conn.close()
        srv.close()

    t = threading.Thread(target=handle, daemon=True)
    t.start()
    return stop, t, received


def _start_mock_qmp_server(sock_path: Path):
    srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    srv.bind(str(sock_path))
    srv.listen(2)
    stop = threading.Event()
    cmds: list[str] = []

    def handle():
        srv.settimeout(0.2)
        while not stop.is_set():
            try:
                conn, _ = srv.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            try:
                conn.sendall(b'{"QMP": {"version": {"qemu": {"major": 10}}, "capabilities": []}}\n')
                f = conn.makefile("rwb")
                for raw in f:
                    msg = json.loads(raw.decode("utf-8"))
                    cmd = msg["execute"]
                    cmds.append(cmd)
                    if cmd == "query-migrate":
                        reply = {"return": {"status": "completed"}}
                    elif cmd == "query-status":
                        reply = {"return": {"running": True, "status": "running"}}
                    else:
                        reply = {"return": {}}
                    conn.sendall((json.dumps(reply) + "\n").encode("utf-8"))
            except OSError:
                pass
            finally:
                conn.close()
        srv.close()

    t = threading.Thread(target=handle, daemon=True)
    t.start()
    return stop, t, cmds


class OpenConnectSimTests(unittest.TestCase):
    def test_png_encoder_magic_and_chunks(self):
        rgb = bytes([255, 0, 0, 0, 255, 0, 0, 0, 255, 255, 255, 255])
        png = encode_png(2, 2, rgb)
        self.assertTrue(png.startswith(b"\x89PNG\r\n\x1a\n"))
        self.assertIn(b"IHDR", png)
        self.assertIn(b"IDAT", png)
        self.assertTrue(png.endswith(b"IEND\xaeB`\x82"))

    def test_sm_conf_pruning_and_opera_gate(self):
        out = build_lean_sm_conf(SAMPLE_SM_CONF, opera_settle_sec=9)
        self.assertIn('watchdog_enable="false"', out)
        self.assertIn('name="opera_ready_gate"', out)
        self.assertIn('args="120 /tmp/opera_ready_flag 9"', out)
        self.assertIn('path="/opt/cmu-lab-gl/bin/opera-lab-wrapper.sh"', out)
        self.assertNotIn("jciRadio", out.split('name="jciMMUI"')[1].split("</service>")[0])
        self.assertIn('value="opera_ready_gate"', out)

    def test_compositor_conf_patch(self):
        oem = (
            "initial-visibility = hide\n"
            "input = /dev/input/filtered-keyboard0, /dev/input/filtered-mouse0, /dev/input/filtered-touchscreen0\n"
        )
        patched = patch_compositor_conf(oem)
        self.assertIn("initial-visibility = show", patched)
        self.assertIn("/dev/input/sim-kbd0, /dev/input/sim-touch0", patched)

    def test_wlxs_derivation_rejects_unknown_bytes(self):
        self.assertIsNone(derive_wlxs_cpu2d(b"not-an-elf"))
        self.assertIsNone(derive_wlxs_cpu2d(b"\x00" * WLXS_KNOWN_ORIGINAL_SIZE))

    def test_vnc_and_input_and_qmp_and_viewer(self):
        with tempfile.TemporaryDirectory(prefix="sim-test-") as tmp:
            td = Path(tmp)
            vnc_sock = td / "vnc.sock"
            inp_sock = td / "input.sock"
            qmp_sock = td / "qmp.sock"

            s1, t1 = _start_mock_vnc_server(vnc_sock)
            s2, t2, recv = _start_mock_input_server(inp_sock)
            s3, t3, cmds = _start_mock_qmp_server(qmp_sock)
            try:
                with VncClient(str(vnc_sock)) as vc:
                    rgb = vc.grab_rgb()
                    self.assertEqual(len(rgb), 8 * 4 * 3)
                    # Pixel (0,0) BGRX=[10,20,30,0] -> RGB=[30,20,10]
                    self.assertEqual(list(rgb[:3]), [30, 20, 10])

                ic = InputBridgeClient(str(inp_sock))
                self.assertTrue(ic.ping())
                self.assertEqual(ic.tap(999, -5), "OK tap 799 0")
                self.assertEqual(ic.key("select"), "OK key enter")
                self.assertEqual(ic.key("cw"), "OK key cw")

                with QmpClient(str(qmp_sock)) as qc:
                    info = qc.save_snapshot_file("file:/tmp/fake.snap")
                    self.assertEqual(info["status"], "completed")
                self.assertIn("stop", cmds)
                self.assertIn("migrate", cmds)
                self.assertIn("cont", cmds)

                srv, cache = start_viewer_server(str(vnc_sock), str(inp_sock), host="127.0.0.1", port=0)
                port = srv.server_address[1]
                try:
                    with urllib.request.urlopen(f"http://127.0.0.1:{port}/") as r:
                        html = r.read().decode("utf-8")
                        self.assertIn("Commander Knob", html)
                    req = urllib.request.Request(
                        f"http://127.0.0.1:{port}/api/input",
                        data=json.dumps({"cmd": "key", "key": "cw"}).encode("utf-8"),
                        headers={"Content-Type": "application/json"},
                        method="POST",
                    )
                    with urllib.request.urlopen(req) as r:
                        res = json.loads(r.read().decode("utf-8"))
                        self.assertTrue(res["ok"])
                        self.assertEqual(res["response"], "OK key cw")
                finally:
                    cache.stop()
                    srv.shutdown()
                    srv.server_close()
            finally:
                s1.set()
                s2.set()
                s3.set()
                t1.join(timeout=2)
                t2.join(timeout=2)
                t3.join(timeout=2)


if __name__ == "__main__":
    unittest.main()
