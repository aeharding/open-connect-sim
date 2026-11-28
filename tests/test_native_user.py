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
            for mp in ("opt", "config-mfg", "sys", "proc", "dev", "tmp"):
                self.assertTrue((paths.rootfs_dir / mp).is_dir(), mp)
            self.assertTrue((paths.rootfs_dir / "var").is_symlink())
            self.assertTrue(paths.compositor_conf.is_file())
            self.assertTrue(paths.sm_conf.is_file())
            self.assertEqual(paths.kernel.read_bytes(), b"FAKEKERNEL")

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
        xml_out = build_native_sm_conf(SAMPLE_SM_XML, opera_settle_sec=1)
        self.assertIn('name="jciNativegui"', xml_out)
        self.assertIn('autorun="no"', xml_out)
        self.assertIn('name="opera_ready_gate"', xml_out)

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
