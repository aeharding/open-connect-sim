# SPDX-License-Identifier: AGPL-3.0-or-later
"""Unit & C-compile tests for lightweight native runner, .up extractor, and CLI."""

from __future__ import annotations

import io
import shutil
import subprocess
import tarfile
import tempfile
import unittest
import zipfile
from pathlib import Path

from cmu_sim.cli import build_parser
from cmu_sim.native_user import (
    _compute_mod_binds,
    build_native_sm_conf,
    ensure_hostgl_native,
    patch_dbus_conf,
)
from cmu_sim.paths import SimPaths, repo_root
from cmu_sim.up_extract import extract_up_firmware, import_rootfs_directory

SAMPLE_SM_XML = """<?xml version="1.0" encoding="UTF-8"?>
<sm_config>
  <sm_server watchdog_enable="true"/>
  <services ping_timeout="1000" start_timeout="1000" reset_board="yes">
    <service type="process" name="dbus_hmi" autorun="yes"/>
    <service type="process" name="dbus_service" autorun="yes"/>
    <service type="process" name="lvds_service" autorun="yes"/>
    <service type="process" name="vim_app" autorun="yes"/>
    <service type="jci_service" name="jciNativegui" autorun="yes"/>
    <service type="jci_service" name="system_mazda_my14" autorun="yes"/>
    <service type="process" name="Opera" path="/jci/opera/opera" autorun="yes"/>
    <service type="jci_service" name="jciMMUI" autorun="yes"/>
    <service type="process" name="audio_manager" autorun="yes"/>
  </services>
</sm_config>
"""


def _make_mock_up(up_path: Path) -> None:
    tar_buf = io.BytesIO()
    with tarfile.open(fileobj=tar_buf, mode="w:gz") as tf:
        def add_bytes(name: str, data: bytes, mode: int = 0o644) -> None:
            ti = tarfile.TarInfo(name=name)
            ti.size = len(data)
            ti.mode = mode
            tf.addfile(ti, io.BytesIO(data))

        add_bytes("etc/wayland/compositor.conf", b"initial-visibility = hide\n")
        add_bytes("jci/sm/sm.conf", SAMPLE_SM_XML.encode("utf-8"))
        add_bytes("jci/gui/apps/system/js/systemApp.js", b"// app\n")
        add_bytes("jci/nng/huge_map.fbl", b"X" * 1024)
        add_bytes("jci/nng/NNG_debugging_OFF.ini", b"!version:0\n")

        sym = tarfile.TarInfo(name="var")
        sym.type = tarfile.SYMTYPE
        sym.linkname = "tmp/var"
        tf.addfile(sym)

    with zipfile.ZipFile(up_path, "w") as zf:
        zf.writestr("rootfs.tar.gz", tar_buf.getvalue())
        zf.writestr("zImage", b"FAKEKERNEL")


class TestNativeUserAndUpExtract(unittest.TestCase):
    def test_extract_up_firmware_prunes_and_creates_mountpoints(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            up_file = root / "test.up"
            _make_mock_up(up_file)
            paths = SimPaths(root / "state")
            mf = extract_up_firmware(paths, up_file)
            self.assertEqual(mf["source_type"], "up")
            self.assertTrue(mf["kernel_extracted"])
            self.assertTrue((paths.rootfs_dir / "jci/gui/apps/system/js/systemApp.js").is_file())
            self.assertFalse((paths.rootfs_dir / "jci/nng/huge_map.fbl").exists())
            self.assertTrue((paths.rootfs_dir / "jci/nng/NNG_debugging_OFF.ini").is_file())
            for mp in ("opt", "config-mfg", "sys", "proc", "dev", "tmp"):
                self.assertTrue((paths.rootfs_dir / mp).is_dir(), mp)
            self.assertTrue((paths.rootfs_dir / "var").is_symlink())
            self.assertTrue(paths.compositor_conf.is_file())
            self.assertTrue(paths.sm_conf.is_file())
            self.assertEqual(paths.kernel.read_bytes(), b"FAKEKERNEL")

    def test_extract_up_preserves_jci_vui(self) -> None:
        from cmu_sim.up_extract import NATIVE_PRUNE_PREFIXES

        self.assertNotIn("jci/vui", NATIVE_PRUNE_PREFIXES)

    def test_import_rootfs_directory(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            src = root / "src_rootfs"
            (src / "etc/wayland").mkdir(parents=True)
            (src / "jci/sm").mkdir(parents=True)
            (src / "etc/wayland/compositor.conf").write_text("initial-visibility = hide\n")
            (src / "jci/sm/sm.conf").write_text(SAMPLE_SM_XML)
            paths = SimPaths(root / "state")
            mf = import_rootfs_directory(paths, src)
            self.assertEqual(mf["source_type"], "rootfs")
            self.assertTrue((paths.rootfs_dir / "opt").is_dir())

    def test_build_native_sm_conf_disables_nativegui(self) -> None:
        import xml.etree.ElementTree as ET

        xml_out = build_native_sm_conf(SAMPLE_SM_XML, opera_settle_sec=1)
        self.assertIn('name="jciNativegui"', xml_out)
        self.assertIn('autorun="no"', xml_out)
        self.assertIn('name="opera_ready_gate"', xml_out)
        self.assertIn('name="normal_state_gate"', xml_out)
        svcs = {el.attrib["name"]: el.attrib for el in ET.fromstring(xml_out).findall(".//service")}
        self.assertEqual(svcs["normal_state_gate"].get("autorun"), "yes")
        ns_deps = [
            d.attrib["value"]
            for el in ET.fromstring(xml_out).findall(".//service")
            if el.attrib.get("name") == "normal_state_gate"
            for d in el.findall("dependency")
        ]
        self.assertEqual(ns_deps, ["audio_manager"])
        self.assertEqual(svcs["Opera"].get("retry_count"), "5")
        self.assertEqual(svcs["jciMMUI"].get("retry_count"), "20")
        self.assertEqual(svcs["system_mazda_my14"].get("retry_count"), "10")
        self.assertIn("--lvds_timeout=300", svcs["system_mazda_my14"].get("args", ""))

    def test_build_native_sm_conf_preserves_open_connect_settings_and_tranlogo(self) -> None:
        import xml.etree.ElementTree as ET

        sm_with_oc = SAMPLE_SM_XML.replace(
            "</services>",
            '    <service type="process" name="tranlogo" path="/jci/gui/tranlogo" ready_flag="/var/run/tranlogo_ready_flag" autorun="no"/>\n'
            '    <service type="process" name="open_connect_nng" path="/bin/busybox" args="sh /tmp/open-connect/feature/nng-speed.sh" autorun="yes">\n'
            '      <dependency type="service" value="stage_navi"/>\n'
            '    </service>\n'
            '    <service type="process" name="open_connect_settings" path="/bin/sh" args="/tmp/open-connect/service.sh boot" autorun="yes">\n'
            '      <dependency type="service" value="stage_3"/>\n'
            '    </service>\n'
            '  </services>',
        )
        xml_out = build_native_sm_conf(sm_with_oc, opera_settle_sec=1)
        self.assertIn('name="open_connect_settings"', xml_out)
        self.assertIn('name="open_connect_nng"', xml_out)
        self.assertIn('value="jciMMUI"', xml_out)
        self.assertNotIn('value="stage_3"', xml_out)
        self.assertNotIn('value="stage_navi"', xml_out)
        svcs = {el.attrib["name"]: el.attrib for el in ET.fromstring(xml_out).findall(".//service")}
        self.assertIn("tranlogo", svcs)
        tl = svcs["tranlogo"]
        self.assertEqual(tl.get("path"), "/opt/cmu-lab-gl/bin/cmu-tranlogo-stub.sh")
        self.assertEqual(tl.get("ready_flag"), "/var/run/tranlogo_ready_flag")
        self.assertEqual(tl.get("started_after_exit_allowed"), "no")
        self.assertEqual(tl.get("exit_allowed"), "yes")
        self.assertEqual(tl.get("autorun"), "no")
        self.assertEqual(tl.get("retry_count"), "0")

    def test_build_bwrap_cmd_preserves_oem_sm_conf_and_sets_emu_env(self) -> None:
        from cmu_sim.native_user import NativeConfig, NativeSession

        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            rootfs = root / "rootfs"
            (rootfs / "jci/sm").mkdir(parents=True)
            (rootfs / "etc/wayland").mkdir(parents=True)
            (rootfs / "usr/bin").mkdir(parents=True)
            (rootfs / "etc/ssh").mkdir(parents=True)
            (rootfs / "jci/sm/sm.conf").write_text(SAMPLE_SM_XML)
            (rootfs / "etc/wayland/compositor.conf").write_text("initial-visibility = hide\n")
            paths = SimPaths(root / "state")
            runner = NativeSession(paths, NativeConfig(writable_rootfs=True))
            runner._prepare_runtime(rootfs)
            cmd = runner._build_bwrap_cmd(rootfs, root / "qemu-arm")
            # /jci/sm/sm.conf must NOT be bind-mounted over the OEM rootfs file
            self.assertNotIn("/jci/sm/sm.conf", cmd)
            # QEMU user-mode emulation env vars for static ARMv7 ELFs must be set
            for key in (
                "CMU_FAKE_MOUNTS",
                "CMU_FAKE_BOOT_ID",
                "CMU_FAKE_NVRAM",
                "CMU_REBOOT_MARKER",
            ):
                self.assertIn(key, cmd)
            # Persistent writable dirs mounted cleanly
            for target in ("/tmp/mnt/data_persist", "/sys/class/nvram/nv-config", "/usr/bin", "/etc/ssh"):
                self.assertIn(target, cmd)
            # ACC GPIO toggle updates virtual /sys/class/gpio/ACC_Sense/value
            acc_file = runner.guest_tmp / "sys/class/gpio/ACC_Sense/value"
            self.assertEqual(acc_file.read_text().strip(), "1")
            runner.set_acc(0)
            self.assertEqual(acc_file.read_text().strip(), "0")
            # USB insert/eject syncs /tmp/.cmu-mounts + /sys/class/block/<slot>
            stick = root / "usb_stick"
            stick.mkdir()
            (stick / "hello.txt").write_text("hi\n")
            runner.usb.insert(stick, slot="sda1")
            mounts_txt = (runner.guest_tmp / ".cmu-mounts").read_text()
            self.assertIn("/dev/sda1 /tmp/mnt/sda1 vfat rw", mounts_txt)
            self.assertTrue((runner.guest_tmp / "sys/class/block/sda1").is_dir())
            # Remounted ro state on sda1 must be preserved when another slot changes
            (runner.guest_tmp / ".cmu-mounts").write_text(
                mounts_txt.replace("vfat rw,", "vfat ro,")
            )
            runner.usb.insert(None, slot="sdb1", preset="empty")
            mounts_txt_both = (runner.guest_tmp / ".cmu-mounts").read_text()
            self.assertIn("/dev/sda1 /tmp/mnt/sda1 vfat ro,", mounts_txt_both)
            self.assertIn("/dev/sdb1 /tmp/mnt/sdb1 vfat rw,", mounts_txt_both)
            runner.usb.eject("sdb1")
            runner.usb.eject("sda1")
            mounts_txt2 = (runner.guest_tmp / ".cmu-mounts").read_text()
            self.assertNotIn("/tmp/mnt/sda1", mounts_txt2)
            self.assertFalse((runner.guest_tmp / "sys/class/block/sda1").exists())

    def test_cli_resolve_exec_sock_prefers_native_session_meta(self) -> None:
        import json
        from cmu_sim.cli import _resolve_exec_sock

        with tempfile.TemporaryDirectory() as td:
            paths = SimPaths(Path(td) / "state")
            run_dir = paths.runs_dir / "nat1"
            run_dir.mkdir(parents=True)
            sock_p = run_dir / "guest_tmp" / "cmu-exec.sock"
            sock_p.parent.mkdir(parents=True)
            sock_p.write_text("")
            (run_dir / "session.json").write_text(json.dumps({"exec_sock": str(sock_p)}))
            self.assertEqual(_resolve_exec_sock(paths, "nat1", None), str(sock_p))
            self.assertEqual(_resolve_exec_sock(paths, "nat1", "/custom.sock"), "/custom.sock")

    def test_syslog_quicktranlogo_fallback_requires_gui_apps_ready(self) -> None:
        import socket
        import time
        from cmu_sim.native_user import NativeConfig, NativeSession

        with tempfile.TemporaryDirectory() as td:
            paths = SimPaths(Path(td) / "state")
            runner = NativeSession(paths, NativeConfig(auto_agree=False))
            runner.guest_tmp.mkdir(parents=True, exist_ok=True)
            runner._t0 = time.monotonic()
            runner._boot_gen = 1
            runner._start_syslog_listener()
            try:
                sock = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
                # Early quicktranlogo warning BEFORE Update clock time must NOT set _home_ev
                sock.sendto(
                    b"<12>SM: Tried to stop a service (quicktranlogo) that is already stopped",
                    str(runner.log_sock),
                )
                time.sleep(2.1)
                self.assertFalse(runner._home_ev.is_set())

                # Once Update clock time arrives on Warn-only boot, fallback must remain
                # blocked past delay_sec (3.5s) until BOTH .cmu-tranlogo-done and
                # AudioManagement exist, proving the readiness gate directly.
                sock.sendto(b"<12>GUI_SYSSETTINGS: Update clock time: 0 : 19", str(runner.log_sock))
                time.sleep(3.8)
                self.assertFalse(runner._home_ev.is_set())

                (runner.guest_tmp / ".cmu-tranlogo-done").write_text("")
                (runner.guest_tmp / "dbus").mkdir(parents=True, exist_ok=True)
                (runner.guest_tmp / "dbus" / "com.xsembedded.service.AudioManagement").write_text("")
                self.assertTrue(runner._home_ev.wait(timeout=5.5))
                sock.close()
            finally:
                runner.stop()

    def test_syslog_quicktranlogo_fallback_blocked_when_auto_agree_or_info_logs(self) -> None:
        import socket
        import time
        from cmu_sim.native_user import NativeConfig, NativeSession

        with tempfile.TemporaryDirectory() as td:
            paths = SimPaths(Path(td) / "state")
            runner = NativeSession(paths, NativeConfig(auto_agree=True))
            runner.guest_tmp.mkdir(parents=True, exist_ok=True)
            runner._t0 = time.monotonic()
            runner._boot_gen = 1
            runner._start_syslog_listener()
            try:
                sock = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
                sock.sendto(b"<14>SYS: SYSTEM_NormalState StateEnter", str(runner.log_sock))
                sock.sendto(
                    b"<12>SM: Tried to stop a service (quicktranlogo) that is already stopped",
                    str(runner.log_sock),
                )
                sock.sendto(b"<12>GUI_SYSSETTINGS: Update clock time: 0 : 19", str(runner.log_sock))
                # Must NOT fire prematurely before real MainMenuTmplt1 on stock/auto_agree boots
                self.assertFalse(runner._home_ev.wait(timeout=4.0))
                sock.sendto(b"<14>GUI: template transition complete for MainMenuTmplt1", str(runner.log_sock))
                self.assertTrue(runner._home_ev.wait(timeout=2.0))
                sock.close()
            finally:
                runner.stop()

    def test_boot_timeout_diag_tracks_syslog_state_and_formats_cleanly(self) -> None:
        import socket
        import time
        from cmu_sim.native_user import NativeConfig, NativeSession

        with tempfile.TemporaryDirectory() as td:
            paths = SimPaths(Path(td) / "state")
            runner = NativeSession(paths, NativeConfig(auto_agree=True))
            runner.guest_tmp.mkdir(parents=True, exist_ok=True)
            runner._t0 = time.monotonic()
            runner._boot_gen = 1
            runner._start_syslog_listener()
            try:
                sock = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
                sock.sendto(b"<14>SYS: SYSTEM_NormalState StateEnter", str(runner.log_sock))
                sock.sendto(
                    b"<14>GUI: * * * * * GUI Settings are received  Sending Global.InitGui event to MMUI. * * * * *",
                    str(runner.log_sock),
                )
                sock.sendto(b"<14>GUI: template transition complete for NoCtrlTmplt1", str(runner.log_sock))
                sock.sendto(b"<11>SM: Opera restarted count[4]", str(runner.log_sock))
                sock.sendto(b"<11>GUI: Websocket Closed Error", str(runner.log_sock))
                deadline = time.monotonic() + 2.0
                while time.monotonic() < deadline and not runner._boot_diag.get("ws_error"):
                    time.sleep(0.05)
                sock.close()
                diag = runner._format_boot_timeout_diag()
                self.assertIn("normal_state=1", diag)
                self.assertIn("init_gui=1", diag)
                self.assertIn("disclaimer=0", diag)
                self.assertIn("tmplt=1", diag)
                self.assertIn("last_tmplt=NoCtrl", diag)
                self.assertIn("info_logs=1", diag)
                self.assertIn("tranlogo_done=0", diag)
                self.assertIn("audio_ready=0", diag)
                self.assertIn("auto_agree=1", diag)
                self.assertIn("ws_error=1", diag)
                self.assertIn("sm_restarts=1", diag)
                (runner.guest_tmp / ".cmu-tranlogo-done").write_text("")
                (runner.guest_tmp / "dbus").mkdir(parents=True, exist_ok=True)
                (runner.guest_tmp / "dbus" / "com.xsembedded.service.AudioManagement").write_text("")
                diag2 = runner._format_boot_timeout_diag()
                self.assertIn("tranlogo_done=1", diag2)
                self.assertIn("audio_ready=1", diag2)
            finally:
                runner.stop()

    def test_prepare_runtime_initial_acc_seeding_and_validation(self) -> None:
        from cmu_sim.native_user import NativeConfig, NativeSession

        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            rootfs = root / "rootfs"
            (rootfs / "jci/sm").mkdir(parents=True)
            (rootfs / "etc/wayland").mkdir(parents=True)
            (rootfs / "usr/bin").mkdir(parents=True)
            (rootfs / "etc/ssh").mkdir(parents=True)
            (rootfs / "jci/sm/sm.conf").write_text(SAMPLE_SM_XML)
            (rootfs / "etc/wayland/compositor.conf").write_text("initial-visibility = hide\n")
            paths = SimPaths(root / "state")
            runner = NativeSession(paths, NativeConfig(writable_rootfs=True))

            runner._prepare_runtime(rootfs, initial_acc=0)
            acc_file = runner.guest_tmp / "sys/class/gpio/ACC_Sense/value"
            self.assertEqual(acc_file.read_text().strip(), "0")

            runner._prepare_runtime(rootfs, preserve_state=True, initial_acc=1)
            self.assertEqual(acc_file.read_text().strip(), "1")

            with self.assertRaises(ValueError):
                runner._prepare_runtime(rootfs, preserve_state=True, initial_acc=2)
            with self.assertRaises(ValueError):
                runner._prepare_runtime(rootfs, preserve_state=True, initial_acc=True)  # type: ignore[arg-type]

    def test_post_homescreen_dialog3_does_not_mark_disclaimer_or_auto_tap(self) -> None:
        import socket
        import time
        from unittest.mock import patch
        from cmu_sim.native_user import NativeConfig, NativeControlClient, NativeSession

        with tempfile.TemporaryDirectory() as td:
            paths = SimPaths(Path(td) / "state")
            runner = NativeSession(paths, NativeConfig(auto_agree=True))
            runner.guest_tmp.mkdir(parents=True, exist_ok=True)
            runner._t0 = time.monotonic()
            runner._boot_gen = 1
            with patch.object(NativeControlClient, "tap") as mock_tap:
                runner._start_syslog_listener()
                try:
                    sock = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
                    sock.sendto(b"<14>GUI: template transition complete for MainMenuTmplt1", str(runner.log_sock))
                    self.assertTrue(runner._home_ev.wait(timeout=2.0))
                    sock.sendto(b"<14>GUI: template transition complete for Dialog3Tmplt2", str(runner.log_sock))
                    deadline = time.monotonic() + 2.0
                    while time.monotonic() < deadline and runner._boot_diag.get("last_tmplt") != "Dialog3":
                        time.sleep(0.05)
                    time.sleep(0.7)
                    sock.close()
                    self.assertIsNone(runner.disclaimer_sec)
                    self.assertFalse(runner._boot_diag.get("disclaimer"))
                    self.assertEqual(runner._boot_diag.get("last_tmplt"), "Dialog3")
                    mock_tap.assert_not_called()
                finally:
                    runner.stop()

    def test_audio_stub_template_syntax_and_tcp_readiness_awk(self) -> None:
        from cmu_sim.overlay import AUDIO_STUB_TEMPLATE

        # Shell syntax check
        r_sh = subprocess.run(["sh", "-n"], input=AUDIO_STUB_TEMPLATE, text=True, capture_output=True)
        self.assertEqual(r_sh.returncode, 0, r_sh.stderr)
        self.assertIn("0A8C", AUDIO_STUB_TEMPLATE)
        self.assertIn("0AF0", AUDIO_STUB_TEMPLATE)
        self.assertIn("0ACE", AUDIO_STUB_TEMPLATE)
        self.assertIn("/tmp/.cmu-tranlogo-done", AUDIO_STUB_TEMPLATE)
        self.assertIn("/bin/busybox sleep 1", AUDIO_STUB_TEMPLATE)
        self.assertNotIn("usleep 1000000", AUDIO_STUB_TEMPLATE)

        # Verify the embedded awk predicate on synthetic /proc/net/tcp tables
        awk_prog = AUDIO_STUB_TEMPLATE.split("/bin/busybox awk '", 1)[1].split("' /proc/net/tcp", 1)[0]
        header = "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid\n"
        ready_tcp = header + (
            "   0: 0100007F:0A8C 00000000:0000 0A 00000000:00000000 00:00000000 00000000 0\n"
            "   1: 0100007F:0A8C 0100007F:C001 01 00000000:00000000 00:00000000 00000000 0\n"
            "   2: 0100007F:0AF0 00000000:0000 0A 00000000:00000000 00:00000000 00000000 0\n"
            "   3: 0100007F:0ACE 00000000:0000 0A 00000000:00000000 00:00000000 00000000 0\n"
        )
        not_ready_tcp = header + (
            "   0: 0100007F:0A8C 00000000:0000 0A 00000000:00000000 00:00000000 00000000 0\n"
            "   2: 0100007F:0AF0 00000000:0000 0A 00000000:00000000 00:00000000 00000000 0\n"
            "   3: 0100007F:0ACE 00000000:0000 0A 00000000:00000000 00:00000000 00000000 0\n"
        )
        r_ok = subprocess.run(["awk", awk_prog], input=ready_tcp, text=True, capture_output=True)
        self.assertEqual(r_ok.returncode, 0, r_ok.stderr)
        r_wait = subprocess.run(["awk", awk_prog], input=not_ready_tcp, text=True, capture_output=True)
        self.assertNotEqual(r_wait.returncode, 0)

    def test_tranlogo_stub_template_syntax_and_contract(self) -> None:
        from cmu_sim.overlay import TRANLOGO_STUB_TEMPLATE

        r_sh = subprocess.run(["sh", "-n"], input=TRANLOGO_STUB_TEMPLATE, text=True, capture_output=True)
        self.assertEqual(r_sh.returncode, 0, r_sh.stderr)
        self.assertIn("/var/run/tranlogo_ready_flag", TRANLOGO_STUB_TEMPLATE)
        self.assertIn("/bin/busybox sleep 2", TRANLOGO_STUB_TEMPLATE)
        self.assertIn("trap ': > /tmp/.cmu-tranlogo-done; exit 0' TERM INT", TRANLOGO_STUB_TEMPLATE)
        self.assertIn("/tmp/.cmu-tranlogo-done", TRANLOGO_STUB_TEMPLATE)
        self.assertIn("CMU_SIM_BOOT stage=tranlogo_done", TRANLOGO_STUB_TEMPLATE)
        self.assertIn("exit 0", TRANLOGO_STUB_TEMPLATE)

    def test_on_disclaimer_retries_while_on_dialog3_and_stops_on_homescreen(self) -> None:
        import socket
        import time
        from unittest.mock import patch
        from cmu_sim.native_user import NativeConfig, NativeControlClient, NativeSession

        with tempfile.TemporaryDirectory() as td:
            paths = SimPaths(Path(td) / "state")
            runner = NativeSession(paths, NativeConfig(auto_agree=True))
            runner.guest_tmp.mkdir(parents=True, exist_ok=True)
            runner._t0 = time.monotonic()
            runner._boot_gen = 1
            taps: list[tuple[int, int]] = []

            def fake_tap(_self, x: int, y: int) -> str:
                taps.append((x, y))
                return "ok"

            with patch.object(NativeControlClient, "tap", fake_tap):
                runner._start_syslog_listener()
                try:
                    sock = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
                    sock.sendto(b"<14>GUI: template transition complete for Dialog3Tmplt1", str(runner.log_sock))
                    # First tap at +0.5s, second retry at +4.5s
                    deadline = time.monotonic() + 6.0
                    while time.monotonic() < deadline and len(taps) < 2:
                        time.sleep(0.1)
                    self.assertEqual(len(taps), 2)
                    # Transition to MainMenuTmplt1 must stop further retries
                    sock.sendto(b"<14>GUI: template transition complete for MainMenuTmplt1", str(runner.log_sock))
                    self.assertTrue(runner._home_ev.wait(timeout=2.0))
                    time.sleep(4.3)
                    self.assertEqual(len(taps), 2)
                    sock.close()
                finally:
                    runner.stop()

    def test_patch_dbus_conf_strips_user_and_tcp_listen(self) -> None:
        raw = (
            "<busconfig><user>cmu</user>"
            "<listen>unix:path=/tmp/x</listen>"
            "<listen>tcp:port=3000,bind=*</listen></busconfig>"
        )
        out = patch_dbus_conf(raw)
        self.assertNotIn("<user>", out)
        self.assertNotIn("tcp:port=3000", out)
        self.assertIn("<listen>unix:path=/tmp/x</listen>", out)

    def test_build_bwrap_cmd_overlays_missing_mod_parent(self) -> None:
        from cmu_sim.native_user import NativeConfig, NativeSession

        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            rootfs = root / "rootfs"
            (rootfs / "jci/gui/apps/system").mkdir(parents=True)
            mod = root / "my_mod"
            mod.mkdir()
            (mod / "app.js").write_text("// mod\n")
            paths = SimPaths(root / "state")
            runner = NativeSession(paths, NativeConfig(mod_dir=mod, mod_target="/jci/gui/apps/_newmod"))
            cmd = runner._build_bwrap_cmd(rootfs, root / "qemu-arm")
            # Must overlay /jci/gui/apps with tmpfs + ro-bind existing siblings before binding _newmod
            self.assertIn("--tmpfs", cmd)
            tmpfs_idx = [i for i, v in enumerate(cmd) if v == "--tmpfs" and cmd[i + 1] == "/jci/gui/apps"]
            self.assertEqual(len(tmpfs_idx), 1)
            bind_idx = [i for i, v in enumerate(cmd) if v == "--bind" and cmd[i + 2] == "/jci/gui/apps/_newmod"]
            self.assertEqual(len(bind_idx), 1)
            self.assertLess(tmpfs_idx[0], bind_idx[0])

    def test_build_bwrap_cmd_clears_host_env(self) -> None:
        from cmu_sim.native_user import NATIVE_INIT_SCRIPT, NativeConfig, NativeSession

        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            rootfs = root / "rootfs"
            rootfs.mkdir()
            paths = SimPaths(root / "state")
            runner = NativeSession(paths, NativeConfig())
            cmd = runner._build_bwrap_cmd(rootfs, root / "qemu-arm")
            self.assertIn("--clearenv", cmd)
            self.assertIn("unset WAYLAND_DISPLAY DISPLAY", NATIVE_INIT_SCRIPT)
            self.assertIn("/config-mfg/passwd", NATIVE_INIT_SCRIPT)

    def test_compute_mod_binds_modes(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            # Single app directory -> /jci/gui/apps/_myapp
            app_dir = root / "myapp"
            (app_dir / "js").mkdir(parents=True)
            (app_dir / "js/app.js").write_text("// hi\n")
            binds = _compute_mod_binds(app_dir, None)
            self.assertEqual(binds, [(app_dir.resolve(), "/jci/gui/apps/_myapp")])

            # Explicit --mod-target
            binds_explicit = _compute_mod_binds(app_dir, "/jci/gui/apps/_openconnect")
            self.assertEqual(binds_explicit, [(app_dir.resolve(), "/jci/gui/apps/_openconnect")])

            # Rootfs-structured mod tree
            tree_dir = root / "overlay"
            (tree_dir / "jci/gui/apps/_custom").mkdir(parents=True)
            f = tree_dir / "jci/gui/apps/_custom/main.js"
            f.write_text("// mod\n")
            binds_tree = _compute_mod_binds(tree_dir, None)
            self.assertEqual(binds_tree, [(f.resolve(), "/jci/gui/apps/_custom/main.js")])

    def test_cli_parses_native_flags(self) -> None:
        p = build_parser()
        ns = p.parse_args([
            "run", "--up", "fw.up", "--backend", "native",
            "--mod-dir", "./my-mod", "--mod-target", "/jci/gui/apps/_openconnect",
            "--headless", "--scale", "1.5", "--screenshot", "out.png",
        ])
        self.assertEqual(ns.up, "fw.up")
        self.assertEqual(ns.backend, "native")
        self.assertEqual(ns.mod_target, "/jci/gui/apps/_openconnect")
        self.assertTrue(ns.headless)
        self.assertAlmostEqual(ns.scale, 1.5)

        ns_q = p.parse_args(["build-qemu", "--user-only"])
        self.assertTrue(ns_q.user_only)

    def test_hostgl_native_compiles_cleanly(self) -> None:
        if not shutil.which("gcc"):
            self.skipTest("gcc not available")
        with tempfile.TemporaryDirectory() as td:
            paths = SimPaths(Path(td))
            bin_path = ensure_hostgl_native(paths, force=True)
            self.assertTrue(bin_path.is_file())
            r = subprocess.run([str(bin_path), "--help"], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0)
            self.assertIn("--gl-sock", r.stderr)

    def test_user_compat_c_compiles_with_host_gcc_syntax(self) -> None:
        if not shutil.which("gcc"):
            self.skipTest("gcc not available")
        src = repo_root() / "guest" / "cmu-user-compat.c"
        with tempfile.TemporaryDirectory() as td:
            out = Path(td) / "compat.o"
            subprocess.check_call([
                "gcc", "-O2", "-Wall", "-Wextra", "-Werror", "-fPIC", "-c",
                str(src), "-o", str(out),
            ])
            self.assertTrue(out.is_file())


if __name__ == "__main__":
    unittest.main()
