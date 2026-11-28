# SPDX-License-Identifier: AGPL-3.0-or-later
"""Comprehensive host unit tests for open-connect-sim."""

from __future__ import annotations

import base64
import gzip
import io
import json
import os
import socket
import struct
import subprocess
import tempfile
import threading
import time
import unittest
import urllib.error
import urllib.request
from pathlib import Path

from cmu_sim.cli import main as cli_main
from cmu_sim.exec_client import ExecAgentClient
from cmu_sim.firmware import (
    WLXS_KNOWN_ORIGINAL_SIZE,
    derive_wlxs_cpu2d,
    import_firmware,
)
from cmu_sim.input_client import InputBridgeClient
from cmu_sim.overlay import assemble_run_initrd, build_lean_sm_conf, patch_compositor_conf
from cmu_sim.paths import SimPaths
from cmu_sim.qmp import QmpClient
from cmu_sim.runner import RunConfig, SimulatorSession
from cmu_sim.viewer import LogRingBuffer, start_viewer_server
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
      <dependency type="service" value="jciBUCPSA"/>
      <dependency type="service" value="jciBLMSettings"/>
    </service>
    <service type="process" name="jciRadio" path="/jci/radio" autorun="yes"/>
    <service type="process" name="jciBUCPSA" path="/jci/bucpsa" autorun="yes"/>
    <service type="process" name="jciVideoctrl" path="/jci/videoctrl" autorun="yes"/>
    <service type="process" name="audio_config" path="/jci/audio" autorun="yes"/>
  </services>
</sm_config>
"""

SAMPLE_COMP_CONF = (
    "initial-visibility = hide\n"
    "input = /dev/input/filtered-keyboard0, /dev/input/filtered-mouse0, /dev/input/filtered-touchscreen0\n"
)


def _start_mock_vnc_server(sock_path: Path, width: int = 8, height: int = 4):
    srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    srv.bind(str(sock_path))
    srv.listen(4)
    stop = threading.Event()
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


def _start_mock_exec_server(sock_path: Path, root: Path):
    srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    srv.bind(str(sock_path))
    srv.listen(4)
    stop = threading.Event()
    state = {"dst": None, "buf": bytearray()}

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
                line = conn.makefile("r", encoding="utf-8").readline().strip()
                if line == "ping":
                    conn.sendall(b"PONG\n")
                elif line.startswith("exec "):
                    cmd = base64.b64decode(line[5:]).decode("utf-8")
                    out = base64.b64encode(f"ran:{cmd}\n".encode()).decode()
                    conn.sendall(f"OK 0 {out}\n".encode())
                elif line.startswith("write_start "):
                    path_s = line.split()[1].lstrip("/")
                    state["dst"] = root / path_s
                    state["buf"] = bytearray()
                    conn.sendall(b"OK\n")
                elif line.startswith("write_chunk "):
                    state["buf"].extend(base64.b64decode(line[12:]))
                    conn.sendall(b"OK\n")
                elif line == "write_end":
                    assert state["dst"] is not None
                    state["dst"].parent.mkdir(parents=True, exist_ok=True)
                    state["dst"].write_bytes(bytes(state["buf"]))
                    conn.sendall(f"OK {len(state['buf'])}\n".encode())
                elif line.startswith("read "):
                    p = root / line[5:].lstrip("/")
                    b64 = base64.b64encode(p.read_bytes()).decode()
                    conn.sendall(f"OK {b64}\n".encode())
                else:
                    conn.sendall(b"ERR unknown\n")
            finally:
                conn.close()
        srv.close()

    t = threading.Thread(target=handle, daemon=True)
    t.start()
    return stop, t


def _start_mock_qmp_server(sock_path: Path, *, fail_migrate: bool = False):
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
                    # Emit an async event before replying to verify QmpClient skips events
                    conn.sendall(b'{"event": "RESUME"}\n')
                    if cmd == "query-migrate":
                        reply = {"return": {"status": "failed" if fail_migrate else "completed"}}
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
        mmui_block = out.split('name="jciMMUI"')[1].split("</service>")[0]
        self.assertNotIn("jciRadio", mmui_block)
        self.assertNotIn("jciBUCPSA", mmui_block)
        self.assertIn('value="opera_ready_gate"', mmui_block)

    def test_compositor_conf_patch(self):
        patched = patch_compositor_conf(SAMPLE_COMP_CONF)
        self.assertIn("initial-visibility = show", patched)
        self.assertIn("/dev/input/sim-kbd0, /dev/input/sim-touch0", patched)

    def test_wlxs_derivation_rejects_unknown_bytes(self):
        self.assertIsNone(derive_wlxs_cpu2d(b"not-an-elf"))
        self.assertIsNone(derive_wlxs_cpu2d(b"\x00" * WLXS_KNOWN_ORIGINAL_SIZE))

    def test_import_and_overlay_and_mod_dir(self):
        with tempfile.TemporaryDirectory(prefix="sim-import-test-") as tmp:
            td = Path(tmp)
            src_root = td / "oem-rootfs"
            (src_root / "etc/wayland").mkdir(parents=True)
            (src_root / "jci/sm").mkdir(parents=True)
            (src_root / "jci/nng").mkdir(parents=True)
            (src_root / "etc/wayland/compositor.conf").write_text(SAMPLE_COMP_CONF)
            (src_root / "jci/sm/sm.conf").write_text(SAMPLE_SM_CONF)
            (src_root / "jci/nng/bigmap.dat").write_bytes(b"X" * 4096)
            kernel = td / "zImage"
            kernel.write_bytes(b"FAKEKERNEL")

            paths = SimPaths(td / "state")
            manifest = import_firmware(paths, rootfs_dir=src_root, kernel=kernel)
            self.assertEqual(manifest["pruned_bytes"], 4096)
            self.assertTrue(paths.base_cpio.is_file())
            # Original rootfs must remain untouched
            self.assertTrue((src_root / "jci/nng/bigmap.dat").is_file())

            # Missing libcmu-mmui-nowatchdog.so must raise FileNotFoundError
            (paths.mesa_stage / "lib/dri").mkdir(parents=True)
            (paths.mesa_stage / "bin").mkdir(parents=True)
            (paths.mesa_stage / "lib/dri/swrast_dri.so").write_bytes(b"SO")
            (paths.mesa_stage / "bin/cmu-input-bridge").write_bytes(b"BIN")
            (paths.mesa_stage / "bin/cmu-wait-opera").write_bytes(b"BIN")
            with self.assertRaises(FileNotFoundError):
                assemble_run_initrd(paths, td / "run1")

            (paths.mesa_stage / "lib/libcmu-mmui-nowatchdog.so").write_bytes(b"SO")
            (paths.mesa_stage / "bin/cmu-exec-agent").write_bytes(b"BIN")
            mod_dir = td / "my-mod"
            (mod_dir / "jci/gui/apps/_openconnect").mkdir(parents=True)
            (mod_dir / "jci/gui/apps/_openconnect/app.js").write_text("console.log('hi');\n")

            run_dir = td / "run2"
            run_dir.mkdir()
            initrd = assemble_run_initrd(paths, run_dir, mod_dir=mod_dir, opera_settle_sec=8)
            self.assertTrue(initrd.is_file())
            with (run_dir / "overlay.cpio").open("rb") as ov_f:
                entries = subprocess.check_output(
                    ["cpio", "-t", "--quiet"],
                    stdin=ov_f,
                    text=True,
                )
            self.assertIn("jci/gui/apps/_openconnect/app.js", entries)
            self.assertIn("opt/cmu-lab-gl/bin/cmu-exec-agent", entries)
            self.assertIn("opt/cmu-lab-gl/lib/libcmu-mmui-nowatchdog.so", entries)

            # Bad gzip archive must raise cleanly
            bad_gz = td / "bad.cpio.gz"
            bad_gz.write_bytes(b"not-a-gzip")
            with self.assertRaises(RuntimeError):
                import_firmware(paths, initramfs_gz=bad_gz, kernel=kernel)

    def test_runner_rejects_snapshot_plus_mod_dir_and_duplicate_lock(self):
        with tempfile.TemporaryDirectory(prefix="sim-runner-test-") as tmp:
            td = Path(tmp)
            paths = SimPaths(td / "state")
            with self.assertRaises(ValueError):
                SimulatorSession(
                    paths,
                    RunConfig(snapshot_in=td / "a.snap", mod_dir=td / "mod"),
                )
            s1 = SimulatorSession(paths, RunConfig(run_name="dup"))
            s1._acquire_lock()
            try:
                s2 = SimulatorSession(paths, RunConfig(run_name="dup"))
                with self.assertRaises(RuntimeError):
                    s2._acquire_lock()
            finally:
                s1._release_lock()

    def test_qmp_failed_migrate_still_resumes_vm(self):
        with tempfile.TemporaryDirectory(prefix="sim-qmp-fail-") as tmp:
            qmp_sock = Path(tmp) / "qmp.sock"
            stop, t, cmds = _start_mock_qmp_server(qmp_sock, fail_migrate=True)
            try:
                with QmpClient(str(qmp_sock)) as qc:
                    with self.assertRaises(RuntimeError):
                        qc.save_snapshot_file("file:/tmp/fail.snap")
                self.assertIn("stop", cmds)
                self.assertIn("cont", cmds)
            finally:
                stop.set()
                t.join(timeout=2)

    def test_exec_agent_client_roundtrip(self):
        with tempfile.TemporaryDirectory(prefix="sim-exec-test-") as tmp:
            td = Path(tmp)
            sock = td / "exec.sock"
            guest_root = td / "guest"
            guest_root.mkdir()
            stop, t = _start_mock_exec_server(sock, guest_root)
            try:
                ec = ExecAgentClient(str(sock))
                self.assertTrue(ec.ping())
                res = ec.exec("echo hi")
                self.assertEqual(res.returncode, 0)
                self.assertEqual(res.output.strip(), "ran:echo hi")

                src_dir = td / "overlay"
                (src_dir / "jci/test").mkdir(parents=True)
                (src_dir / "jci/test/hello.txt").write_bytes(b"hello-world")
                count = ec.push_dir(src_dir, "/")
                self.assertEqual(count, 1)
                self.assertEqual(ec.read_bytes("/jci/test/hello.txt"), b"hello-world")
            finally:
                stop.set()
                t.join(timeout=2)

    def test_vnc_and_input_and_viewer_etag_cors_and_logs(self):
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
                    self.assertEqual(list(rgb[:3]), [30, 20, 10])

                ic = InputBridgeClient(str(inp_sock))
                self.assertTrue(ic.ping())
                self.assertEqual(ic.tap(999, -5), "OK tap 799 0")
                self.assertEqual(ic.key("select"), "OK key enter")

                with QmpClient(str(qmp_sock)) as qc:
                    info = qc.save_snapshot_file("file:/tmp/fake.snap")
                    self.assertEqual(info["status"], "completed")
                self.assertEqual(cmds[-1], "cont")

                ring = LogRingBuffer(maxlen=10)
                ring.append("[  1.0s] GUI_FRAMEWORK ready")
                srv, cache = start_viewer_server(
                    str(vnc_sock), str(inp_sock), host="127.0.0.1", port=0, log_buffer=ring
                )
                port = srv.server_address[1]
                try:
                    # Wait for first cached frame
                    deadline = time.monotonic() + 3.0
                    etag = None
                    while time.monotonic() < deadline:
                        try:
                            with urllib.request.urlopen(f"http://127.0.0.1:{port}/api/frame.png") as r:
                                self.assertEqual(r.status, 200)
                                self.assertEqual(r.headers.get("Access-Control-Allow-Origin"), "*")
                                self.assertEqual(r.headers.get("Access-Control-Allow-Private-Network"), "true")
                                etag = r.headers.get("ETag")
                                break
                        except urllib.error.HTTPError:
                            time.sleep(0.05)
                    self.assertIsNotNone(etag)

                    # Verify 304 Not Modified on matching ETag
                    req304 = urllib.request.Request(
                        f"http://127.0.0.1:{port}/api/frame.png",
                        headers={"If-None-Match": etag},
                    )
                    with self.assertRaises(urllib.error.HTTPError) as ctx:
                        urllib.request.urlopen(req304)
                    self.assertEqual(ctx.exception.code, 304)
                    ctx.exception.close()

                    # Verify /api/frame.png?wait=1 returns 304 when unchanged (short timeout test via immediate 200 without ETag)
                    with urllib.request.urlopen(f"http://127.0.0.1:{port}/api/frame.png?wait=1") as r_wait:
                        self.assertEqual(r_wait.status, 200)
                        self.assertEqual(r_wait.headers.get("ETag"), etag)

                    # Verify /api/stream emits multipart/x-mixed-replace PNG frames
                    with urllib.request.urlopen(f"http://127.0.0.1:{port}/api/stream", timeout=3.0) as r_st:
                        self.assertIn("multipart/x-mixed-replace", r_st.headers.get("Content-Type", ""))
                        chunk = r_st.read(64)
                        self.assertIn(b"--frame", chunk)

                    # Verify /api/logs and /api/status
                    logs_j = json.loads(urllib.request.urlopen(f"http://127.0.0.1:{port}/api/logs").read())
                    self.assertIn("[  1.0s] GUI_FRAMEWORK ready", logs_j["lines"])
                    st_j = json.loads(urllib.request.urlopen(f"http://127.0.0.1:{port}/api/status").read())
                    self.assertTrue(st_j["has_frame"])

                    # Verify POST /api/input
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

    def test_cli_validation_and_doctor_strict(self):
        with tempfile.TemporaryDirectory(prefix="sim-cli-test-") as tmp:
            rc = cli_main(["--state-dir", tmp, "doctor", "--strict"])
            self.assertEqual(rc, 1)
            rc_tap = cli_main(["--state-dir", tmp, "input", "tap", "100"])
            self.assertEqual(rc_tap, 2)

    def test_long_unix_socket_path_and_control_dir_fallback(self):
        with tempfile.TemporaryDirectory(prefix="sim-long-") as tmp:
            deep = Path(tmp) / ("a" * 40) / ("b" * 40) / ("c" * 35)
            deep.mkdir(parents=True)
            sock_path = deep / "input.sock"
            self.assertGreater(len(str(sock_path)), 110)

            # Bind via /proc/self/fd so the server itself works at >110-byte path
            dirfd = os.open(str(deep), os.O_RDONLY | os.O_DIRECTORY)
            srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            try:
                srv.bind(f"/proc/self/fd/{dirfd}/input.sock")
                srv.listen(2)
            finally:
                os.close(dirfd)
            stop = threading.Event()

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
                        conn.recv(64)
                        conn.sendall(b"PONG\n")
                    finally:
                        conn.close()
                srv.close()

            t = threading.Thread(target=handle, daemon=True)
            t.start()
            try:
                ic = InputBridgeClient(str(sock_path))
                self.assertTrue(ic.ping(timeout=2.0))
            finally:
                stop.set()
                t.join(timeout=2)

            # SimulatorSession automatically shortens control_dir when default exceeds 95 bytes
            sess = SimulatorSession(SimPaths(deep), RunConfig(run_name="deep-ci-run"))
            self.assertLessEqual(len(str(sess.input_sock)), 95)


if __name__ == "__main__":
    unittest.main()
