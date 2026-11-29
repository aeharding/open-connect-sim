# SPDX-License-Identifier: AGPL-3.0-or-later
"""Unit tests for virtual USB manager, CLI subcommands, and HTML5 viewer /api/usb."""

from __future__ import annotations

import json
import socket
import tempfile
import threading
import unittest
import urllib.error
import urllib.request
from pathlib import Path

from cmu_sim.cli import build_parser, main as cli_main
from cmu_sim.paths import SimPaths
from cmu_sim.usb import UsbManager, discover_usb_presets, parse_usb_spec, validate_usb_slot
from cmu_sim.viewer import start_viewer_server


def _free_port() -> int:
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


class TestVirtualUsb(unittest.TestCase):
    def test_validate_and_parse_usb_specs(self) -> None:
        self.assertEqual(validate_usb_slot("sda1"), "sda1")
        self.assertEqual(validate_usb_slot("sdb1"), "sdb1")
        with self.assertRaises(ValueError):
            validate_usb_slot("../etc")
        with self.assertRaises(ValueError):
            validate_usb_slot("sda0")

        self.assertEqual(parse_usb_spec("./usb-folder"), ("sda1", "./usb-folder", None))
        self.assertEqual(parse_usb_spec("sdb1=./other"), ("sdb1", "./other", None))
        self.assertEqual(parse_usb_spec("empty"), ("sda1", None, "empty"))
        self.assertEqual(parse_usb_spec("sdb1=empty"), ("sdb1", None, "empty"))

    def test_native_usb_insert_replace_eject_and_presets(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            run_dir = root / "run"
            guest_tmp = run_dir / "guest_tmp"
            (guest_tmp / "mnt").mkdir(parents=True)

            usb_dir = root / "fixtures"
            fix1 = usb_dir / "openconnect-usb"
            (fix1 / "nested").mkdir(parents=True)
            (fix1 / "run.sh").write_text("#!/bin/sh\necho hi\n")
            (fix1 / "nested" / "config.json").write_text('{"ok":true}\n')
            single = usb_dir / "update.txt"
            single.write_text("hello\n")

            presets = discover_usb_presets(usb_dir)
            labels = [p["label"] for p in presets]
            self.assertIn("Empty USB drive", labels)
            self.assertIn("openconnect-usb (folder)", labels)
            self.assertIn("update.txt (file)", labels)

            mgr = UsbManager(run_dir, backend="native", guest_tmp=guest_tmp, usb_dir=usb_dir)
            self.assertEqual(mgr.status(), {})

            # Insert directory into sda1
            st = mgr.insert(fix1, slot="sda1")
            self.assertEqual(st.slot, "sda1")
            self.assertEqual(st.guest_path, "/tmp/mnt/sda1")
            self.assertEqual(st.alt_path, "/mnt/sda1")
            self.assertEqual(st.file_count, 2)
            self.assertTrue((guest_tmp / "mnt/sda1/run.sh").is_file())
            self.assertTrue((guest_tmp / "mnt/sda1/nested/config.json").is_file())

            # Replace sda1 atomically with a single file
            st2 = mgr.insert(single, slot="sda1")
            self.assertEqual(st2.file_count, 1)
            self.assertFalse((guest_tmp / "mnt/sda1/run.sh").exists())
            self.assertEqual((guest_tmp / "mnt/sda1/update.txt").read_text(), "hello\n")

            # Insert empty drive into sdb1
            st_b = mgr.insert(None, slot="sdb1", preset="empty")
            self.assertEqual(st_b.slot, "sdb1")
            self.assertEqual(st_b.file_count, 0)
            self.assertTrue((guest_tmp / "mnt/sdb1").is_dir())
            self.assertEqual(sorted(mgr.status().keys()), ["sda1", "sdb1"])

            # Eject sda1 and then eject_all
            self.assertTrue(mgr.eject("sda1"))
            self.assertFalse((guest_tmp / "mnt/sda1").exists())
            self.assertEqual(list(mgr.status().keys()), ["sdb1"])
            self.assertEqual(mgr.eject_all(), ["sdb1"])
            self.assertEqual(mgr.status(), {})

    def test_usb_manager_on_change_callback(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            run_dir = root / "run"
            guest_tmp = run_dir / "guest_tmp"
            (guest_tmp / "mnt").mkdir(parents=True)
            events: list[tuple[str, str, int]] = []
            mgr = UsbManager(
                run_dir,
                backend="native",
                guest_tmp=guest_tmp,
                on_change=lambda action, slot, slots: events.append((action, slot, len(slots))),
            )
            mgr.insert(None, slot="sda1", preset="empty")
            mgr.eject("sda1")
            self.assertEqual(events, [("insert", "sda1", 1), ("eject", "sda1", 0)])

    def test_cli_usb_subcommands_and_run_flags(self) -> None:
        p = build_parser()
        ns = p.parse_args([
            "run", "--usb", "./a", "--usb", "sdb1=empty", "--usb-dir", "./fixtures", "--web-port", "8088"
        ])
        self.assertEqual(ns.usb, ["./a", "sdb1=empty"])
        self.assertEqual(ns.usb_dir, "./fixtures")
        self.assertEqual(ns.web_port, 8088)

        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            state_dir = root / "state"
            paths = SimPaths(state_dir)
            run_dir = paths.runs_dir / "s1"
            guest_tmp = run_dir / "guest_tmp"
            (guest_tmp / "mnt").mkdir(parents=True)
            (run_dir / "session.json").write_text(
                json.dumps({"backend": "native", "guest_tmp": str(guest_tmp), "control_dir": str(run_dir / "control")})
            )
            src = root / "stick"
            src.mkdir()
            (src / "payload.bin").write_bytes(b"abc")

            rc = cli_main(["--state-dir", str(state_dir), "usb", "--name", "s1", "insert", str(src), "--slot", "sda1"])
            self.assertEqual(rc, 0)
            self.assertEqual((guest_tmp / "mnt/sda1/payload.bin").read_bytes(), b"abc")

            rc = cli_main(["--state-dir", str(state_dir), "usb", "--name", "s1", "status"])
            self.assertEqual(rc, 0)

            rc = cli_main(["--state-dir", str(state_dir), "usb", "--name", "s1", "eject", "--slot", "sda1"])
            self.assertEqual(rc, 0)
            self.assertFalse((guest_tmp / "mnt/sda1").exists())

    def test_viewer_usb_rest_api_and_dropdown_html(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            run_dir = root / "run"
            guest_tmp = run_dir / "guest_tmp"
            (guest_tmp / "mnt").mkdir(parents=True)
            usb_dir = root / "usb_fixtures"
            fx = usb_dir / "demo-stick"
            fx.mkdir(parents=True)
            (fx / "hello.txt").write_text("world")

            ctrl_sock = root / "ctrl.sock"
            srv_sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            srv_sock.bind(str(ctrl_sock))
            srv_sock.listen(4)
            stop_ev = threading.Event()

            def dummy_ctrl() -> None:
                srv_sock.settimeout(0.1)
                while not stop_ev.is_set():
                    try:
                        conn, _ = srv_sock.accept()
                    except socket.timeout:
                        continue
                    except OSError:
                        break
                    with conn:
                        conn.recv(1024)
                        conn.sendall(b"OK\n")

            t = threading.Thread(target=dummy_ctrl, daemon=True)
            t.start()

            mgr = UsbManager(run_dir, backend="native", guest_tmp=guest_tmp, usb_dir=usb_dir)
            port = _free_port()
            server, cache = start_viewer_server(
                None,
                None,
                host="127.0.0.1",
                port=port,
                native_ctrl_sock=str(ctrl_sock),
                usb_manager=mgr,
            )
            try:
                base = f"http://127.0.0.1:{port}"
                html = urllib.request.urlopen(base + "/").read().decode("utf-8")
                self.assertIn('id="usbSlot"', html)
                self.assertIn('id="usbSource"', html)
                self.assertIn("Insert USB", html)

                st0 = json.loads(urllib.request.urlopen(base + "/api/usb").read().decode("utf-8"))
                self.assertTrue(st0["ok"])
                self.assertTrue(st0["available"])
                self.assertEqual(st0["slots"], {})
                self.assertTrue(any("demo-stick" in p["label"] for p in st0["presets"]))

                req = urllib.request.Request(
                    base + "/api/usb",
                    data=json.dumps({"action": "insert", "slot": "sda1", "source": str(fx)}).encode("utf-8"),
                    headers={"Content-Type": "application/json"},
                    method="POST",
                )
                ins = json.loads(urllib.request.urlopen(req).read().decode("utf-8"))
                self.assertTrue(ins["ok"])
                self.assertEqual(ins["slot"]["guest_path"], "/tmp/mnt/sda1")
                self.assertEqual((guest_tmp / "mnt/sda1/hello.txt").read_text(), "world")

                req_ej = urllib.request.Request(
                    base + "/api/usb",
                    data=json.dumps({"action": "eject", "slot": "sda1"}).encode("utf-8"),
                    headers={"Content-Type": "application/json"},
                    method="POST",
                )
                ej = json.loads(urllib.request.urlopen(req_ej).read().decode("utf-8"))
                self.assertTrue(ej["ok"])
                self.assertTrue(ej["ejected"])
                self.assertFalse((guest_tmp / "mnt/sda1").exists())
            finally:
                stop_ev.set()
                cache.stop()
                server.shutdown()
                server.server_close()
                srv_sock.close()


if __name__ == "__main__":
    unittest.main()
