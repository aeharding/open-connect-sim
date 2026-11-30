# SPDX-License-Identifier: AGPL-3.0-or-later
"""Lightweight native Linux runner (`bwrap` + static `qemu-arm` + native C GLES2 window).

Runs 100% unmodified Mazda Connect ARMv7 userspace binaries directly on the host
Linux kernel with:
  - Zero kernel boot (~12-16s cold boot to real Home Screen)
  - Zero root / sudo / binfmt_misc / Docker at runtime (unprivileged userns via bwrap)
  - Zero web browser (direct native Linux EGL/GLES2/Wayland/SDL2/X11 host window)
  - Live host `--mod-dir` bind-mount directly into the running CMU filesystem
"""

from __future__ import annotations

import fcntl
import json
import os
import shutil
import signal
import socket
import subprocess
import sys
import threading
import time
import uuid
import xml.etree.ElementTree as ET
from dataclasses import dataclass
from pathlib import Path
from typing import Optional

from .exec_client import ExecAgentClient, ExecResult
from .overlay import (
    AUDIO_STUB_TEMPLATE,
    TRANLOGO_STUB_TEMPLATE,
    build_lean_sm_conf,
    patch_compositor_conf,
)
from .paths import SimPaths, repo_root
from .usb import DEFAULT_USB_SLOT, UsbManager, UsbSlotState, parse_usb_spec, validate_usb_slot
from .viewer import LogRingBuffer, start_viewer_server

NATIVE_OPERA_WRAPPER = """#!/bin/sh
export LD_PRELOAD=/opt/cmu-lab-gl/lib/libcmu-user-compat.so
if [ -f /opt/cmu-lab-gl/lib/libcmu-fastmem.so ]; then
    export LD_PRELOAD="/opt/cmu-lab-gl/lib/libcmu-user-compat.so:/opt/cmu-lab-gl/lib/libcmu-fastmem.so"
fi
if [ -x /opt/cmu-lab-gl/bin/cmu-hostgl-probe ] && /opt/cmu-lab-gl/bin/cmu-hostgl-probe; then
    export LD_LIBRARY_PATH="/opt/cmu-lab-gl/hostgl:/opt/cmu-lab-gl/lib:/jci/lib:/usr/lib:/lib"
    echo "CMU_LAB_OPERA_GL mode=hostgl"
else
    export LD_LIBRARY_PATH="/opt/cmu-lab-gl/lib:/jci/lib:/usr/lib:/lib"
    export EGL_PLATFORM=wayland
    export LIBGL_ALWAYS_SOFTWARE=1
    export GALLIUM_DRIVER=softpipe
    export LIBGL_DRIVERS_PATH="/opt/cmu-lab-gl/lib/dri"
    echo "CMU_LAB_OPERA_GL mode=softpipe"
fi
export XDG_RUNTIME_DIR="/tmp"
export WAYLAND_DISPLAY="wayland-0"
export FREETYPE_FONT_SET=YES
export OPERA_DIR="/jci/opera/opera_dir"
if [ ! -d /tmp/opera_home ]; then
    /bin/busybox cp -a /jci/opera/opera_home /tmp/opera_home 2>/dev/null || /bin/busybox mkdir -p /tmp/opera_home
fi
export OPERA_HOME="/tmp/opera_home/"
export OPERA_FONTS="/jci/fonts"
cd /jci/opera
echo "CMU_LAB_OPERA_LAUNCH pid=$$ args=$*"
(
  i=0
  while [ $i -lt 90 ]; do
    sleep 4
    LD_LIBRARY_PATH=/usr/lib:/lib /usr/bin/ivi-shell -a JCI_OPERA_PRIMARY:255 -f JCI_OPERA_PRIMARY >/dev/null 2>&1 || true
    i=$((i + 1))
  done
) &
exec /jci/opera/opera "$@" --noHWAccel --noWatchdogs 2>&1
"""

NATIVE_INIT_SCRIPT = """#!/bin/sh
unset WAYLAND_DISPLAY DISPLAY
export PATH=/sbin:/bin:/usr/sbin:/usr/bin:/jci/bin:/jci/scripts
export LD_LIBRARY_PATH=/jci/lib:/usr/lib:/lib
export XDG_RUNTIME_DIR=/tmp
export JCI_HMI_BUS=unix:path=/tmp/dbus_hmi_socket
export JCI_SERVICE_BUS=unix:path=/tmp/dbus_service_socket
export DBUS_SESSION_BUS_ADDRESS=unix:path=/tmp/dbus_hmi_socket
export V4LCAPTURE_DBUS_ADDRESS=unix:path=/tmp/dbus_hmi_socket
export CMU_HOSTGL_SOCK=/tmp/cmu-hostgl.sock
export CMU_USER_NO_SETUID=1
export WAYLAND_IVI_SURFACE_ID=2

echo "export JCI_SERVICE_BUS=$JCI_SERVICE_BUS JCI_HMI_BUS=$JCI_HMI_BUS" > /tmp/dbus.env
echo "$JCI_HMI_BUS" > /tmp/var/run/dbus/v4lcapture.address
if [ ! -f /config-mfg/passwd ] && [ -f /jci/integration/config-mfg-bak/passwd ]; then
    /bin/busybox cp /jci/integration/config-mfg-bak/passwd /config-mfg/passwd 2>/dev/null || true
    /bin/busybox chmod 644 /config-mfg/passwd 2>/dev/null || true
fi

if [ -x /opt/cmu-lab-gl/bin/cmu-exec-agent ]; then
    LD_PRELOAD=/opt/cmu-lab-gl/lib/libcmu-user-compat.so /opt/cmu-lab-gl/bin/cmu-exec-agent unix:/tmp/cmu-exec.sock >/tmp/exec-agent.log 2>&1 &
fi

echo "CMU_SIM_BOOT stage=dbus_start"
LD_PRELOAD=/opt/cmu-lab-gl/lib/libcmu-user-compat.so /usr/bin/dbus-daemon --fork --config-file=/etc/dbus-1/hmi.conf
LD_PRELOAD=/opt/cmu-lab-gl/lib/libcmu-user-compat.so /usr/bin/dbus-daemon --fork --config-file=/etc/dbus-1/service.conf
echo "CMU_SIM_BOOT stage=dbus_done"

CMU_USER_FAKE_MEM=1 LD_PRELOAD=/opt/cmu-lab-gl/lib/libcmu-user-compat.so /usr/bin/wayland-viv-compositor >/tmp/compositor.log 2>&1 &
i=0
while [ ! -S /tmp/wayland-0 ] && [ $i -lt 80 ]; do
    /bin/busybox usleep 100000
    i=$((i + 1))
done
echo "CMU_SIM_BOOT stage=wayland_ready polls=$i"

SMCFG_NORMALMODE=/jci/sm/sm.conf
SMCFG_WCPMODE=/jci/sm/sm_WCP.conf
if /bin/busybox grep -q "open-connect-boot-select" /usr/bin/autostart 2>/dev/null; then
    /bin/busybox awk '
        /# Open Connect: one native worker/ { in_blk=1 }
        in_blk {
            if (/get_board_type\\.sh/) exit
            if (/\\. \\/jci\\/scripts\\/start_normal_mode\\.sh/) next
            if (/\\/jci\\/jci -b=libjci\\.so/) next
            if (/^[ \\t]*sleep 1[ \\t]*$/) next
            print
        }
    ' /usr/bin/autostart > /tmp/.cmu-oc-hook.sh
    if [ -s /tmp/.cmu-oc-hook.sh ]; then
        . /tmp/.cmu-oc-hook.sh
        echo "CMU_SIM_BOOT stage=oc_hook_done oc_result=${oc_result:-none} smcfg=$SMCFG_NORMALMODE"
    fi
fi

/jci/scripts/get_board_type.sh >/dev/null 2>&1
if [ $? -eq 2 ]; then
    SMCFG_SELECTED="$SMCFG_WCPMODE"
else
    SMCFG_SELECTED="$SMCFG_NORMALMODE"
fi
echo "$SMCFG_SELECTED" > /tmp/.cmu-sm-src
echo "CMU_SIM_BOOT stage=sm_cfg_req src=$SMCFG_SELECTED"
i=0
while [ ! -f /tmp/.cmu-sm-cfg-ready ] && [ $i -lt 100 ]; do
    /bin/busybox usleep 50000
    i=$((i + 1))
done
if [ -f /tmp/.cmu-sim-sm.conf ]; then
    SMCFG_RUN=/tmp/.cmu-sim-sm.conf
else
    SMCFG_RUN=/tmp/.cmu-default-sm.conf
fi

LD_PRELOAD=/opt/cmu-lab-gl/lib/libcmu-user-compat.so /jci/lvds/lvds_service >/tmp/lvds.log 2>&1 &
echo $! > /tmp/lvds_service.pid
/bin/busybox sleep 999999 &
echo $! > /tmp/vim_app.pid
LD_PRELOAD=/opt/cmu-lab-gl/lib/libcmu-user-compat.so:/opt/cmu-lab-gl/lib/libcmu-mmui-nowatchdog.so /jci/sm/sm -f "$SMCFG_RUN" -e /tmp/smevents.txt &
echo "CMU_SIM_BOOT stage=sm_launched smcfg=$SMCFG_RUN"

while true; do
    /bin/busybox sleep 60
done
"""


def build_native_sm_conf(oem_sm_xml: str, opera_settle_sec: int = 1) -> str:
    """Extend lean sm.conf for native user-mode (disable unused jciNativegui to avoid log spam)."""
    lean = build_lean_sm_conf(oem_sm_xml, opera_settle_sec=opera_settle_sec)
    root = ET.fromstring(lean)
    for svc in root.findall(".//service"):
        if svc.attrib.get("name") == "jciNativegui":
            svc.set("autorun", "no")
    return '<?xml version="1.0" encoding="UTF-8"?>\n' + ET.tostring(root, encoding="unicode")


def patch_dbus_conf(oem_xml: str) -> str:
    """Keep D-Bus daemons local-only and userns-safe (no user switching or host TCP listeners)."""
    import re
    out = re.sub(r"<user>[^<]*</user>", "", oem_xml)
    out = re.sub(r"<listen>tcp:[^<]*</listen>", "", out)
    return out


def ensure_hostgl_native(paths: SimPaths, *, force: bool = False) -> Path:
    """Compile host/cmu-hostgl-native.c -> paths.hostgl_bin if missing or out of date."""
    out = paths.hostgl_bin
    src = repo_root() / "host" / "cmu-hostgl-native.c"
    proto = repo_root() / "guest" / "hostgl" / "cmu_hostgl_proto.h"
    if not src.is_file():
        if out.is_file():
            return out
        raise FileNotFoundError(f"Missing native HostGL renderer source: {src}")

    needs_build = force or not out.is_file()
    if not needs_build:
        out_m = out.stat().st_mtime
        if src.stat().st_mtime > out_m or (proto.is_file() and proto.stat().st_mtime > out_m):
            needs_build = True
    if not needs_build:
        return out

    cc = shutil.which("gcc") or shutil.which("cc")
    if not cc:
        raise RuntimeError("C compiler (gcc/cc) not found; install gcc + zlib1g-dev to build cmu-hostgl-native")
    out.parent.mkdir(parents=True, exist_ok=True)
    tmp = out.with_suffix(".tmp")
    subprocess.check_call([
        cc, "-O2", "-Wall", "-Wextra",
        "-o", str(tmp),
        str(src),
        "-ldl", "-lz", "-lpthread",
    ])
    os.replace(tmp, out)
    out.chmod(0o755)
    return out


class NativeControlClient:
    """Line-oriented Unix socket client for `cmu-hostgl-native --ctrl-sock`."""

    def __init__(self, sock_path: str | Path, timeout: float = 5.0) -> None:
        self.sock_path = str(sock_path)
        self.timeout = timeout

    def send(self, line: str) -> str:
        s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        s.settimeout(self.timeout)
        try:
            s.connect(self.sock_path)
            s.sendall((line.strip() + "\n").encode("utf-8"))
            data = s.recv(4096)
            return data.decode("utf-8", "replace").strip()
        finally:
            s.close()

    def tap(self, x: int, y: int) -> str:
        return self.send(f"tap {int(x)} {int(y)}")

    def key(self, name: str) -> str:
        return self.send(f"key {name}")

    def screenshot(self, output_path: str | Path) -> str:
        out = str(Path(output_path).resolve())
        Path(out).parent.mkdir(parents=True, exist_ok=True)
        return self.send(f"screenshot {out}")

    def stats(self) -> str:
        return self.send("stats")

    def quit(self) -> str:
        return self.send("quit")


def _compute_mod_binds(mod_dir: Path, mod_target: Optional[str]) -> list[tuple[Path, str]]:
    """Return list of (host_path, guest_path) bind-mounts for live mod editing."""
    mod_dir = mod_dir.resolve()
    if not mod_dir.is_dir():
        raise FileNotFoundError(f"--mod-dir not found: {mod_dir}")

    # Mode A: Explicit --mod-target mounts the whole directory straight onto that guest path.
    if mod_target:
        tgt = "/" + mod_target.lstrip("/")
        return [(mod_dir, tgt)]

    # Mode B: Rootfs-structured mod dir (contains top-level jci/, usr/, etc/, or config/).
    top_names = {p.name for p in mod_dir.iterdir()}
    if top_names & {"jci", "usr", "etc", "config"}:
        binds: list[tuple[Path, str]] = []
        for p in sorted(mod_dir.rglob("*")):
            if p.is_file() or p.is_symlink():
                rel = p.relative_to(mod_dir).as_posix()
                binds.append((p, "/" + rel))
        return binds

    # Mode C: Direct app folder (e.g. ./my-app containing js/, css/, index.html) ->
    # bind-mount live onto /jci/gui/apps/<name> (or /jci/gui/apps/_openconnect).
    app_name = mod_dir.name if mod_dir.name.startswith("_") else f"_{mod_dir.name}"
    return [(mod_dir, f"/jci/gui/apps/{app_name}")]


def _find_free_x_display() -> str:
    for disp in range(90, 140):
        if not Path(f"/tmp/.X{disp}-lock").exists() and not Path(f"/tmp/.X11-unix/X{disp}").exists():
            return f":{disp}"
    return ":99"


@dataclass
class NativeConfig:
    run_name: str = "default"
    mod_dir: Optional[Path] = None
    mod_target: Optional[str] = None
    usb_specs: tuple[str, ...] = ()
    usb_dir: Optional[Path] = None
    web_port: Optional[int] = None
    web_host: str = "127.0.0.1"
    auto_agree: bool = True
    headless: bool = False
    scale: float = 1.0
    title: str = "Mazda Connect CMU"
    opera_settle_sec: int = 1
    timeout_sec: Optional[float] = None
    screenshot_out: Optional[Path] = None
    writable_rootfs: bool = True
    board_wcp: bool = False
    verbose: bool = False


class NativeSession:
    """Manages the native GLES2 host window + unprivileged bwrap/qemu-arm CMU session."""

    def __init__(self, paths: SimPaths, cfg: NativeConfig) -> None:
        self.paths = paths
        self.cfg = cfg
        self.run_dir = paths.runs_dir / cfg.run_name
        self.control_dir = self.run_dir / "control"
        self.guest_tmp = self.run_dir / "guest_tmp"
        self.cfg_dir = self.run_dir / "cfg"
        self.opt_stage = self.run_dir / "opt_cmu_lab_gl"
        self.persist_dir = self.run_dir / "persist"
        self.persist_data = self.persist_dir / "data_persist"
        self.persist_nvram = self.persist_dir / "nvram"
        self.rw_usr_bin = self.persist_dir / "usr_bin"
        self.rw_etc_ssh = self.persist_dir / "etc_ssh"
        self.ctrl_sock = self.control_dir / "ctrl.sock"
        self.gl_sock = self.guest_tmp / "cmu-hostgl.sock"
        self.touch_sock = self.guest_tmp / "cmu-in-touch.sock"
        self.kbd_sock = self.guest_tmp / "cmu-in-kbd.sock"
        self.exec_sock = self.guest_tmp / "cmu-exec.sock"
        self.log_sock = self.guest_tmp / "dev_log"
        self._usb_devnum_seq = 1
        self._usb_devnums: dict[str, int] = {}
        self.usb = UsbManager(
            self.run_dir,
            backend="native",
            guest_tmp=self.guest_tmp,
            usb_dir=cfg.usb_dir,
            on_change=self._on_usb_change,
        )

        self._stop_ev = threading.Event()
        self._home_ev = threading.Event()
        self._boot_gen = 0
        self._boot_error: Optional[str] = None
        self._threads: list[threading.Thread] = []
        self._t0 = 0.0
        self._xvfb: Optional[subprocess.Popen] = None
        self._hostgl: Optional[subprocess.Popen] = None
        self._guest: Optional[subprocess.Popen] = None
        self._log_srv: Optional[socket.socket] = None
        self._viewer_server = None
        self._viewer_cache = None
        self._log_ring = LogRingBuffer(maxlen=500)
        self._log_lines: list[str] = []
        self._log_lock = threading.Lock()
        self._mounts_lock = threading.Lock()
        self._rootfs_dir: Optional[Path] = None
        self.disclaimer_sec: Optional[float] = None
        self.home_sec: Optional[float] = None
        self._boot_diag: dict[str, object] = {}

    def _validate_prereqs(self) -> tuple[Path, Path, Path]:
        if not shutil.which("bwrap"):
            raise RuntimeError("bubblewrap (`bwrap`) not found on PATH. Install it (e.g. `sudo apt install bubblewrap`).")
        if not self.paths.rootfs_dir.is_dir():
            raise FileNotFoundError(
                f"Extracted firmware rootfs not found at {self.paths.rootfs_dir}. "
                "Run `cmu-sim import --up path/to/firmware.up` (or `--rootfs <dir>`) first."
            )
        if not self.paths.qemu_user_bin.is_file():
            raise FileNotFoundError(
                f"Static qemu-arm user-mode binary not found at {self.paths.qemu_user_bin}. "
                "Run `cmu-sim build-qemu --user-only` first."
            )
        compat_so = self.paths.mesa_stage / "lib" / "libcmu-user-compat.so"
        if not compat_so.is_file():
            raise FileNotFoundError(
                f"Missing guest compat shim at {compat_so}. Run `cmu-sim build-mesa` first."
            )
        hostgl_bin = ensure_hostgl_native(self.paths)
        return self.paths.rootfs_dir, self.paths.qemu_user_bin, hostgl_bin

    def _on_usb_change(self, action: str, slot: str, slots: dict[str, UsbSlotState]) -> None:
        if action == "insert":
            self._usb_devnum_seq += 1
            self._usb_devnums[slot] = self._usb_devnum_seq
        elif action == "eject":
            self._usb_devnums.pop(slot, None)
        self._sync_usb_sysfs_and_mounts(slots)

    def _sync_usb_sysfs_and_mounts(self, slots: Optional[dict[str, UsbSlotState]] = None) -> None:
        if not self.guest_tmp.is_dir():
            return
        if slots is None:
            slots = self.usb.status()
        with self._mounts_lock:
            # Update virtual /sys/bus/usb/devices and /sys/class/block/<slot>
            usb_bus = self.guest_tmp / "sys/bus/usb/devices"
            blk_cls = self.guest_tmp / "sys/class/block"
            usb_bus.mkdir(parents=True, exist_ok=True)
            blk_cls.mkdir(parents=True, exist_ok=True)
            for child in list(usb_bus.iterdir()):
                shutil.rmtree(child, ignore_errors=True)
            for child in list(blk_cls.iterdir()):
                if child.is_symlink() or child.is_file():
                    child.unlink(missing_ok=True)
                else:
                    shutil.rmtree(child, ignore_errors=True)

            mount_lines = [
                "rootfs / rootfs rw 0 0",
                "/dev/ffx01p1 / relfs ro,noatime 0 0",
                "/dev/mmcblk0p2 /tmp/mnt/data_persist relfs rw,noatime 0 0",
            ]
            mounts_file = self.guest_tmp / ".cmu-mounts"
            lock_file = self.guest_tmp / ".cmu-mounts.lock"
            with lock_file.open("a+") as lf:
                fcntl.flock(lf.fileno(), fcntl.LOCK_EX)
                try:
                    existing_usb: dict[str, str] = {}
                    if mounts_file.is_file():
                        try:
                            for ln in mounts_file.read_text().splitlines():
                                if ln.startswith("/dev/ffx01p1 / relfs "):
                                    mount_lines[1] = ln
                                elif ln.startswith("/dev/sd") and " vfat " in ln:
                                    parts = ln.split()
                                    if len(parts) >= 2 and parts[1].startswith("/tmp/mnt/"):
                                        existing_usb[parts[1].rsplit("/", 1)[-1]] = ln
                        except OSError:
                            pass

                    for idx, slot in enumerate(sorted(slots.keys()), start=1):
                        dev_id = f"1-{idx}"
                        devnum = self._usb_devnums.setdefault(slot, idx + 1)
                        dev_dir = usb_bus / dev_id
                        blk_dir = dev_dir / "block" / slot
                        blk_dir.mkdir(parents=True, exist_ok=True)
                        (dev_dir / "idVendor").write_text("0781\n")
                        (dev_dir / "idProduct").write_text("5583\n")
                        (dev_dir / "devnum").write_text(f"{devnum}\n")
                        (blk_cls / slot).symlink_to(f"../../bus/usb/devices/{dev_id}/block/{slot}")
                        mount_lines.append(
                            existing_usb.get(
                                slot,
                                f"/dev/{slot} /tmp/mnt/{slot} vfat rw,relatime,fmask=0022,dmask=0022 0 0",
                            )
                        )

                    tmp_m = self.guest_tmp / ".cmu-mounts.tmp"
                    tmp_m.write_text("\n".join(mount_lines) + "\n")
                    os.replace(tmp_m, mounts_file)
                finally:
                    fcntl.flock(lf.fileno(), fcntl.LOCK_UN)

    def _init_persistent_storage(self, rootfs_dir: Path) -> None:
        if self.persist_dir.exists():
            shutil.rmtree(self.persist_dir, ignore_errors=True)
        self.persist_data.mkdir(parents=True, exist_ok=True)
        (self.persist_nvram / "keys").mkdir(parents=True, exist_ok=True)
        for nm in ("add", "remove", "commit"):
            (self.persist_nvram / nm).write_text("")
        if self.cfg.writable_rootfs:
            src_ub = rootfs_dir / "usr/bin"
            src_ssh = rootfs_dir / "etc/ssh"
            if src_ub.is_dir():
                shutil.copytree(src_ub, self.rw_usr_bin, symlinks=True)
            if src_ssh.is_dir():
                shutil.copytree(src_ssh, self.rw_etc_ssh, symlinks=True)

    def _handle_sm_cfg_request(self, src_guest_path: str) -> None:
        rootfs_dir = self._rootfs_dir
        if rootfs_dir is None:
            return
        if src_guest_path.startswith("/tmp/"):
            host_src = self.guest_tmp / src_guest_path[5:]
        else:
            host_src = rootfs_dir / src_guest_path.lstrip("/")
        if not host_src.is_file():
            host_src = self.paths.sm_conf if self.paths.sm_conf.is_file() else (rootfs_dir / "jci/sm/sm.conf")
        sm_xml = build_native_sm_conf(host_src.read_text(), opera_settle_sec=self.cfg.opera_settle_sec)
        dst = self.guest_tmp / ".cmu-sim-sm.conf"
        tmp_dst = self.guest_tmp / ".cmu-sim-sm.conf.tmp"
        tmp_dst.write_text(sm_xml)
        os.replace(tmp_dst, dst)
        (self.guest_tmp / ".cmu-sm-cfg-ready").write_text("1\n")

    def _prepare_runtime(
        self,
        rootfs_dir: Path,
        *,
        preserve_state: bool = False,
        keep_usb: bool = False,
        initial_acc: int = 1,
    ) -> None:
        if isinstance(initial_acc, bool) or initial_acc not in (0, 1):
            raise ValueError(f"initial_acc must be 0 or 1, got {initial_acc!r}")
        self._rootfs_dir = rootfs_dir
        self.run_dir.mkdir(parents=True, exist_ok=True)
        saved_usb: dict[str, UsbSlotState] = {}
        if preserve_state and keep_usb:
            saved_usb = self.usb.status()

        if not preserve_state:
            self._init_persistent_storage(rootfs_dir)

        for d in (self.control_dir, self.guest_tmp, self.cfg_dir, self.opt_stage):
            if d.exists():
                shutil.rmtree(d, ignore_errors=True)
            d.mkdir(parents=True, exist_ok=True)

        # Populate volatile guest /tmp and /sys stubs
        for sub in (
            "dbus", "var/run/dbus", "var/lib/dbus", "var/log/running_log", "var/tmp",
            "mnt/data", "mnt/data_persist", "redirlogs",
            "sys/devices/virtual/input",
            "sys/devices/virtual/thermal/thermal_zone0",
            "sys/devices/virtual/block/ffx01/queue",
            "sys/class/gpio/gpiochip0",
            "sys/class/gpio/gpiochip224",
            "sys/class/nvram/nv-config",
            "sys/bus/usb/devices",
            "sys/class/block",
        ):
            (self.guest_tmp / sub).mkdir(parents=True, exist_ok=True)

        (self.guest_tmp / "sys/devices/virtual/thermal/thermal_zone0/temp").write_text("40000\n")
        (self.guest_tmp / "sys/devices/virtual/thermal/thermal_zone0/trip_point_0_temp").write_text("105000\n")
        (self.guest_tmp / "sys/devices/virtual/block/ffx01/dev").write_text("253:16\n")
        ra_p = self.guest_tmp / "sys/devices/virtual/block/ffx01/queue/read_ahead_kb"
        ra_p.write_text("128\n")
        ra_p.chmod(0o644)
        (self.guest_tmp / "sys/class/gpio/gpiochip0/vim").write_text("0\n")
        (self.guest_tmp / "sys/class/gpio/gpiochip224/vim").write_text("0\n")
        wcp_val = "1" if self.cfg.board_wcp else "0"
        acc_val = str(initial_acc)
        for g, val in (
            ("ACC_Sense", acc_val), ("CAN_Ignition_Status", "1"), ("Power Hold", "1"),
            ("MAP_Normal_Mode", "1"), ("MAP_Powerdown_Ready", "0"), ("Reset VIP", "1"),
            ("Reverse", "0"), ("Safe_Shutdown", "0"),
            ("DO_CAM_PWR_EN", "0"), ("DO_MAP_BOOT_FAIL", "0"), ("DO_MIC_PWR_EN", "0"), ("Emergency", "0"),
            ("DI_TP1056", wcp_val), ("DI_TP1029", "0"),
        ):
            gd = self.guest_tmp / "sys/class/gpio" / g
            gd.mkdir(parents=True, exist_ok=True)
            (gd / "value").write_text(val + "\n")
            (gd / "direction").write_text("in\n")
            (gd / "edge").write_text("none\n")

        # Unique per-boot RFC4122 boot_id for /proc/sys/kernel/random/boot_id
        (self.guest_tmp / ".cmu-boot-id").write_text(f"{uuid.uuid4()}\n")

        # Stage /opt/cmu-lab-gl overlay (symlinks + hostgl + wrappers)
        for sub in ("lib", "bin", "hostgl"):
            src_sub = self.paths.mesa_stage / sub
            dst_sub = self.opt_stage / sub
            if src_sub.is_dir():
                shutil.copytree(src_sub, dst_sub, symlinks=True, dirs_exist_ok=True)
            else:
                dst_sub.mkdir(parents=True, exist_ok=True)

        opera_wrap = self.opt_stage / "bin" / "opera-lab-wrapper.sh"
        opera_wrap.write_text(NATIVE_OPERA_WRAPPER)
        opera_wrap.chmod(0o755)
        audio_stub = self.opt_stage / "bin" / "cmu-audio-stub.sh"
        audio_stub.write_text(AUDIO_STUB_TEMPLATE)
        audio_stub.chmod(0o755)
        tranlogo_stub = self.opt_stage / "bin" / "cmu-tranlogo-stub.sh"
        tranlogo_stub.write_text(TRANLOGO_STUB_TEMPLATE)
        tranlogo_stub.chmod(0o755)

        # Generate patched configs (keep /jci/sm/sm.conf 100% untouched OEM bytes!)
        comp_src = self.paths.compositor_conf if self.paths.compositor_conf.is_file() else (rootfs_dir / "etc/wayland/compositor.conf")
        sm_src = self.paths.sm_conf if self.paths.sm_conf.is_file() else (rootfs_dir / "jci/sm/sm.conf")
        (self.cfg_dir / "compositor.conf").write_text(patch_compositor_conf(comp_src.read_text()))
        default_sm_xml = build_native_sm_conf(sm_src.read_text(), opera_settle_sec=self.cfg.opera_settle_sec)
        (self.cfg_dir / "sm.conf").write_text(default_sm_xml)
        (self.guest_tmp / ".cmu-default-sm.conf").write_text(default_sm_xml)
        for dbus_name in ("hmi.conf", "service.conf"):
            src_d = rootfs_dir / "etc/dbus-1" / dbus_name
            if src_d.is_file():
                (self.cfg_dir / dbus_name).write_text(patch_dbus_conf(src_d.read_text()))

        init_sh = self.guest_tmp / "init.sh"
        init_sh.write_text(NATIVE_INIT_SCRIPT)
        init_sh.chmod(0o755)

        if self.usb.state_file.exists():
            self.usb.state_file.unlink()
        if preserve_state:
            if keep_usb:
                for slot, st in saved_usb.items():
                    self.usb.insert(st.source, slot=slot, preset=st.preset, label=st.label)
            else:
                self._usb_devnums.clear()
        else:
            self._usb_devnums.clear()
            for spec in self.cfg.usb_specs:
                slot, source, preset = parse_usb_spec(spec)
                st = self.usb.insert(source, slot=slot, preset=preset)
                print(f"[usb] inserted {st.label!r} at {st.guest_path} ({st.file_count} files)", flush=True)

        self._sync_usb_sysfs_and_mounts()

        (self.run_dir / "session.json").write_text(
            json.dumps(
                {
                    "backend": "native",
                    "run_name": self.cfg.run_name,
                    "control_dir": str(self.control_dir),
                    "ctrl_sock": str(self.ctrl_sock),
                    "exec_sock": str(self.exec_sock),
                    "guest_tmp": str(self.guest_tmp),
                    "usb_dir": str(self.cfg.usb_dir) if self.cfg.usb_dir else None,
                    "headless": self.cfg.headless,
                },
                indent=2,
            ) + "\n"
        )

    def _start_syslog_listener(self) -> None:
        if self.log_sock.exists():
            self.log_sock.unlink()
        s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
        s.bind(str(self.log_sock))
        os.chmod(self.log_sock, 0o666)
        s.settimeout(0.25)
        self._log_srv = s

        boot_gen = self._boot_gen
        auto_agree = bool(self.cfg.auto_agree)
        tapped = False
        gui_apps_ready = False
        quicktranlogo_stopped = False
        quicktranlogo_fallback_started = False
        info_logs_seen = False
        diag: dict[str, object] = {
            "auto_agree": auto_agree,
            "normal_state": False,
            "init_gui": False,
            "disclaimer": False,
            "tmplt_count": 0,
            "last_tmplt": "none",
            "info_logs": False,
            "gui_apps": False,
            "quicktranlogo": False,
            "ws_error": False,
            "sm_restarts": 0,
        }
        self._boot_diag = diag
        client = NativeControlClient(self.ctrl_sock, timeout=5.0)

        def on_disclaimer() -> None:
            for attempt in range(3):
                wait_s = 0.5 if attempt == 0 else 4.0
                if self._stop_ev.wait(timeout=wait_s):
                    return
                if (
                    self._boot_gen != boot_gen
                    or self._home_ev.is_set()
                    or diag.get("last_tmplt") != "Dialog3"
                ):
                    return
                try:
                    client.tap(400, 415)
                    suffix = "" if attempt == 0 else f" (retry {attempt})"
                    print(
                        f"[+{time.monotonic() - self._t0:.2f}s] Auto-accepted Disclaimer (tap 400, 415){suffix}",
                        flush=True,
                    )
                except Exception as e:
                    if self.cfg.verbose:
                        print(f"[warn] auto-agree tap failed: {e}", file=sys.stderr, flush=True)

        def on_quicktranlogo_home_fallback(delay_sec: float) -> None:
            # When Info-level syslog is suppressed (e.g. Open Connect base=1 startup
            # optimizations), GuiFramework's MainMenuTmplt1 Info line is silenced.
            # Require BOTH syssettingsApp's Warn "Update clock time:" AND SM's Warn
            # quicktranlogo stop in either order, plus cmu-tranlogo-stub.sh and
            # cmu-audio-stub.sh completion (bounded 35s), before marking Home Screen
            # ready, and never fire on auto_agree=True or Info-logging boots.
            tranlogo_done = self.guest_tmp / ".cmu-tranlogo-done"
            audio_ready = self.guest_tmp / "dbus" / "com.xsembedded.service.AudioManagement"
            wait_deadline = time.monotonic() + 35.0
            while time.monotonic() < wait_deadline and not (
                tranlogo_done.is_file() and audio_ready.is_file()
            ):
                if (
                    self._stop_ev.is_set()
                    or self._boot_gen != boot_gen
                    or self._home_ev.is_set()
                    or auto_agree
                    or info_logs_seen
                ):
                    return
                if self._stop_ev.wait(timeout=0.2):
                    return
            if self._stop_ev.wait(timeout=delay_sec):
                return
            if (
                self._stop_ev.is_set()
                or self._boot_gen != boot_gen
                or self._home_ev.is_set()
                or auto_agree
                or info_logs_seen
            ):
                return
            dt_now = time.monotonic() - self._t0
            if self.home_sec is None:
                self.home_sec = dt_now
            print(f"[+{dt_now:.2f}s] Mazda Connect Home Screen ready!", flush=True)
            self._home_ev.set()

        def maybe_arm_fallback(delay_sec: float) -> None:
            nonlocal quicktranlogo_fallback_started
            if (
                not auto_agree
                and not info_logs_seen
                and gui_apps_ready
                and quicktranlogo_stopped
                and not quicktranlogo_fallback_started
                and not self._home_ev.is_set()
            ):
                quicktranlogo_fallback_started = True
                threading.Thread(target=on_quicktranlogo_home_fallback, args=(delay_sec,), daemon=True).start()

        tracked_svcs = ("Opera", "jciMMUI", "jciAppsdk", "jciDbapi", "system_mazda_my14")

        def loop() -> None:
            nonlocal tapped, gui_apps_ready, quicktranlogo_stopped, info_logs_seen
            while not self._stop_ev.is_set() and self._boot_gen == boot_gen:
                try:
                    raw = s.recv(4096)
                except socket.timeout:
                    continue
                except OSError:
                    break
                if self._boot_gen != boot_gen:
                    break
                line = raw.decode("latin1", "replace").strip()
                dt = time.monotonic() - self._t0
                if "JCIDBUS_conn_poll" not in line:
                    self._record_log(f"[+{dt:.2f}s] [syslog] {line}")
                    if self.cfg.verbose:
                        print(f"[+{dt:.2f}s] [syslog] {line}", flush=True)
                if "SYSTEM_NormalState" in line and "StateEnter" in line:
                    info_logs_seen = True
                    diag["info_logs"] = True
                    diag["normal_state"] = True
                    print(f"[+{dt:.2f}s] SYSTEM_NormalState reached", flush=True)
                elif "Sending Global.InitGui event to MMUI" in line:
                    info_logs_seen = True
                    diag["info_logs"] = True
                    diag["init_gui"] = True
                elif "Update clock time:" in line:
                    gui_apps_ready = True
                    diag["gui_apps"] = True
                    maybe_arm_fallback(3.5)
                elif "template transition complete for Dialog3Tmplt" in line:
                    info_logs_seen = True
                    gui_apps_ready = True
                    diag["info_logs"] = True
                    diag["gui_apps"] = True
                    diag["tmplt_count"] = int(diag["tmplt_count"]) + 1
                    diag["last_tmplt"] = "Dialog3"
                    if not self._home_ev.is_set():
                        diag["disclaimer"] = True
                        if self.disclaimer_sec is None:
                            self.disclaimer_sec = dt
                        print(f"[+{dt:.2f}s] Disclaimer screen ready", flush=True)
                        if auto_agree and not tapped:
                            tapped = True
                            threading.Thread(target=on_disclaimer, daemon=True).start()
                elif "template transition complete for MainMenuTmplt" in line:
                    info_logs_seen = True
                    gui_apps_ready = True
                    diag["info_logs"] = True
                    diag["gui_apps"] = True
                    diag["tmplt_count"] = int(diag["tmplt_count"]) + 1
                    diag["last_tmplt"] = "MainMenu"
                    if self.home_sec is None:
                        self.home_sec = dt
                    if not self._home_ev.is_set():
                        print(f"[+{dt:.2f}s] Mazda Connect Home Screen ready!", flush=True)
                        self._home_ev.set()
                elif "template transition complete for " in line:
                    info_logs_seen = True
                    gui_apps_ready = True
                    diag["info_logs"] = True
                    diag["gui_apps"] = True
                    diag["tmplt_count"] = int(diag["tmplt_count"]) + 1
                    for cls in ("NoCtrl", "List2", "OffScreen"):
                        if f"for {cls}Tmplt" in line:
                            diag["last_tmplt"] = cls
                            break
                    else:
                        diag["last_tmplt"] = "other"
                elif "Tried to stop a service (quicktranlogo) that is already stopped" in line:
                    quicktranlogo_stopped = True
                    diag["quicktranlogo"] = True
                    maybe_arm_fallback(2.5)
                elif "Websocket Closed Error" in line or "retry limit reached" in line:
                    diag["ws_error"] = True
                    print(f"[+{dt:.2f}s] GUI WebSocket error observed", flush=True)
                else:
                    for svc in tracked_svcs:
                        if svc in line and "retry_count[0]" in line:
                            print(f"[+{dt:.2f}s] SM exhausted {svc} retries", flush=True)
                            break
                        if svc in line and "restarted" in line:
                            diag["sm_restarts"] = int(diag["sm_restarts"]) + 1
                            print(f"[+{dt:.2f}s] SM restarted {svc}", flush=True)
                            break

        t = threading.Thread(target=loop, daemon=True)
        t.start()
        self._threads.append(t)

    def _start_hostgl(self, hostgl_bin: Path) -> None:
        headless = self.cfg.headless or (not os.environ.get("WAYLAND_DISPLAY") and not os.environ.get("DISPLAY"))
        env = os.environ.copy()

        # In headless mode on minimal servers without libEGL.so.1, auto-spawn Xvfb if DISPLAY is unset.
        if headless and not env.get("DISPLAY"):
            has_egl = any(
                Path(p).exists()
                for p in ("/usr/lib/x86_64-linux-gnu/libEGL.so.1", "/usr/lib/libEGL.so.1", "/usr/lib64/libEGL.so.1")
            )
            xvfb_bin = shutil.which("Xvfb")
            if not has_egl and xvfb_bin:
                disp = _find_free_x_display()
                self._xvfb = subprocess.Popen(
                    [xvfb_bin, disp, "-screen", "0", "800x480x24", "-nolisten", "tcp"],
                    stdout=subprocess.DEVNULL,
                    stderr=subprocess.DEVNULL,
                )
                time.sleep(0.35)
                env["DISPLAY"] = disp
                env.setdefault("LIBGL_ALWAYS_SOFTWARE", "1")

        args = [
            str(hostgl_bin),
            "--gl-sock", str(self.gl_sock),
            "--touch-sock", str(self.touch_sock),
            "--kbd-sock", str(self.kbd_sock),
            "--ctrl-sock", str(self.ctrl_sock),
            "--title", self.cfg.title,
            "--scale", f"{self.cfg.scale:.2f}",
            "--screenshot-dir", str(self.run_dir),
        ]
        if headless:
            args.append("--headless")

        self._hostgl = subprocess.Popen(
            args,
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
        )

        def pump_hostgl() -> None:
            assert self._hostgl and self._hostgl.stdout
            for line in self._hostgl.stdout:
                if self.cfg.verbose or "FATAL" in line or "GL ready:" in line or "saved screenshot:" in line or "backend:" in line:
                    print(f"[+{time.monotonic() - self._t0:.2f}s] {line}", end="", flush=True)

        threading.Thread(target=pump_hostgl, daemon=True).start()

        deadline = time.monotonic() + 10.0
        while time.monotonic() < deadline:
            if self._hostgl.poll() is not None:
                raise RuntimeError(f"cmu-hostgl-native exited early (rc={self._hostgl.returncode})")
            if self.gl_sock.exists() and self.ctrl_sock.exists():
                return
            time.sleep(0.05)
        raise RuntimeError("Timed out waiting for cmu-hostgl-native sockets")

    def _build_bwrap_cmd(self, rootfs_dir: Path, qemu_user: Path) -> list[str]:
        cmd = [
            "bwrap",
            "--clearenv",
            "--setenv", "PATH", "/sbin:/bin:/usr/sbin:/usr/bin:/jci/bin:/jci/scripts",
            "--setenv", "HOME", "/tmp",
            "--unshare-user", "--uid", "0", "--gid", "0",
            "--unshare-pid",
            "--die-with-parent",
            "--ro-bind", str(rootfs_dir), "/",
            "--dev", "/dev",
            "--proc", "/proc",
            "--dir", "/dev/input",
            "--tmpfs", "/opt",
            "--tmpfs", "/config-mfg",
            "--bind", str(self.guest_tmp), "/tmp",
            "--bind", str(self.guest_tmp / "sys"), "/sys",
            "--ro-bind", str(self.opt_stage), "/opt/cmu-lab-gl",
            "--ro-bind", str(qemu_user), "/tmp/.cmu-qemu-arm",
            "--bind", str(self.log_sock), "/dev/log",
            "--ro-bind", str(self.cfg_dir / "compositor.conf"), "/etc/wayland/compositor.conf",
        ]
        if self.persist_data.is_dir():
            cmd += ["--bind", str(self.persist_data), "/tmp/mnt/data_persist"]
        if self.persist_nvram.is_dir():
            cmd += ["--bind", str(self.persist_nvram), "/sys/class/nvram/nv-config"]
        if self.cfg.writable_rootfs:
            if self.rw_usr_bin.is_dir():
                cmd += ["--bind", str(self.rw_usr_bin), "/usr/bin"]
            if self.rw_etc_ssh.is_dir():
                cmd += ["--bind", str(self.rw_etc_ssh), "/etc/ssh"]
        for dbus_name in ("hmi.conf", "service.conf"):
            p = self.cfg_dir / dbus_name
            if p.is_file():
                cmd += ["--ro-bind", str(p), f"/etc/dbus-1/{dbus_name}"]

        if self.cfg.mod_dir is not None:
            binds = _compute_mod_binds(self.cfg.mod_dir, self.cfg.mod_target)
            # For targets that do not yet exist inside the read-only OEM rootfs
            # (for example, adding a new app under /jci/gui/apps/_openconnect),
            # mount a writable tmpfs over the deepest existing ancestor and
            # re-bind all original siblings read-only so bwrap can create the
            # new mountpoint without mutating rootfs_dir.
            overlaid_parents: set[str] = set()
            for host_p, guest_p in binds:
                rel = guest_p.lstrip("/")
                if not (rootfs_dir / rel).exists():
                    cur = Path(guest_p).parent
                    while str(cur) != "/" and not (rootfs_dir / str(cur).lstrip("/")).exists():
                        cur = cur.parent
                    parent_str = str(cur)
                    if parent_str != "/" and parent_str not in overlaid_parents:
                        overlaid_parents.add(parent_str)
                        cmd += ["--tmpfs", parent_str]
                        host_parent = rootfs_dir / parent_str.lstrip("/")
                        for child in sorted(host_parent.iterdir(), key=lambda p: p.name):
                            child_guest = f"{parent_str.rstrip('/')}/{child.name}"
                            if child.is_symlink():
                                cmd += ["--symlink", os.readlink(child), child_guest]
                            else:
                                cmd += ["--ro-bind", str(child), child_guest]
                cmd += ["--bind", str(host_p), guest_p]
                print(f"[mod] live bind-mount: {host_p} -> {guest_p}", flush=True)

        cmd += [
            "--setenv", "CMU_QEMU_SELF_EXEC", "/tmp/.cmu-qemu-arm",
            "--setenv", "CMU_FAKE_MOUNTS", "/tmp/.cmu-mounts",
            "--setenv", "CMU_FAKE_BOOT_ID", "/tmp/.cmu-boot-id",
            "--setenv", "CMU_FAKE_NVRAM", "/sys/class/nvram/nv-config",
            "--setenv", "CMU_REBOOT_MARKER", "/tmp/.cmu-reboot-requested",
            "/tmp/.cmu-qemu-arm", "/bin/sh", "/tmp/init.sh",
        ]
        return cmd

    def _record_log(self, line: str) -> None:
        self._log_ring.append(line)
        with self._log_lock:
            self._log_lines.append(line)

    def logs(self) -> list[str]:
        with self._log_lock:
            return list(self._log_lines)

    def insert_usb(
        self,
        source: Optional[str | Path] = None,
        *,
        slot: str = DEFAULT_USB_SLOT,
        preset: Optional[str] = None,
        label: Optional[str] = None,
    ) -> UsbSlotState:
        return self.usb.insert(source, slot=slot, preset=preset, label=label)

    def eject_usb(self, slot: str = DEFAULT_USB_SLOT) -> bool:
        return self.usb.eject(slot=slot)

    def usb_status(self) -> dict[str, UsbSlotState]:
        return self.usb.status()

    def usb_host_path(self, slot: str = DEFAULT_USB_SLOT) -> Path:
        return self.usb.host_slot_path(slot)

    def _wait_exec_sock(self, timeout: float = 10.0) -> None:
        deadline = time.monotonic() + min(timeout, 10.0)
        while not self.exec_sock.exists() and time.monotonic() < deadline:
            time.sleep(0.05)

    def exec(self, command: str, *, timeout: float = 30.0) -> ExecResult:
        self._wait_exec_sock(timeout)
        deadline = time.monotonic() + min(timeout, 5.0)
        while True:
            try:
                return ExecAgentClient(str(self.exec_sock)).exec(command, timeout=timeout)
            except (ConnectionRefusedError, FileNotFoundError):
                if time.monotonic() >= deadline:
                    raise
                time.sleep(0.05)

    def push_file(self, local_path: str | Path, guest_path: str) -> int:
        self._wait_exec_sock()
        return ExecAgentClient(str(self.exec_sock)).push_file(local_path, guest_path)

    def push_dir(self, local_dir: str | Path, guest_root: str = "/") -> int:
        self._wait_exec_sock()
        return ExecAgentClient(str(self.exec_sock)).push_dir(local_dir, guest_root)

    def set_acc(self, value: int) -> None:
        val_p = self.guest_tmp / "sys/class/gpio/ACC_Sense/value"
        val_p.parent.mkdir(parents=True, exist_ok=True)
        val_p.write_text(f"{int(value)}\n")

    def reboot_requested(self) -> bool:
        return (self.guest_tmp / ".cmu-reboot-requested").is_file()

    def wait_for_reboot_request(self, *, timeout: float = 15.0) -> bool:
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if self.reboot_requested():
                return True
            time.sleep(0.1)
        return False

    def trigger_usb_autoupdate(self, slot: str = DEFAULT_USB_SLOT, *, timeout: float = 30.0) -> ExecResult:
        s = validate_usb_slot(slot)
        usb_port = "A" if s == "sda1" else "B"
        # Simulate Mazda's real USB hotplug sequence:
        # 1. Deliver MMUI usbaudio TimedSbn_ConnectionStatus (UMASS Connected) to Opera.
        # 2. Run the USB drive's autoupdate payload.
        usbaudio_js = (
            "javascript:void(setTimeout(function(){"
            "if(window.framework&&typeof framework.routeMmuiMsg==='function'){"
            "framework.routeMmuiMsg({msgType:'msg',uiaId:'usbaudio',"
            "msgId:'TimedSbn_ConnectionStatus',"
            f"params:{{payload:{{status:'Connected',type:'UMASS',usb:'{usb_port}',name:'USB'}}}}}});"
            "}"
            "},0))"
        )
        cmd = (
            f"if [ ! -f /tmp/mnt/{s}/jci-autoupdate ]; then echo 'missing jci-autoupdate' >&2; exit 2; fi; "
            f"if [ ! -f /tmp/mnt/{s}/open-connect/run.sh ]; then echo 'missing open-connect/run.sh' >&2; exit 3; fi; "
            f"sh /tmp/mnt/{s}/open-connect/run.sh; "
            f"rc=$?; "
            f"if [ $rc -eq 0 ] && [ -f /tmp/open-connect/feature/runtime.js ]; then "
            f"dbus-send --address=unix:path=/tmp/dbus_hmi_socket --type=method_call "
            f"--print-reply --reply-timeout=5000 "
            f"--dest=com.jci.OPERA_IHU_PRIMARY /com/jci/OPERA_IHU_PRIMARY "
            f"com.jci.opera_IHU_PRIMARY.Navigate \"string:{usbaudio_js}\" >/dev/null || rc=$?; "
            f"fi; "
            f"exit $rc"
        )
        return self.exec(cmd, timeout=timeout)

    def _format_boot_timeout_diag(self) -> str:
        """Return a clean-room, single-line numeric/boolean boot readiness summary."""
        import re

        d = dict(self._boot_diag)
        parts = [
            f"normal_state={int(bool(d.get('normal_state')))}",
            f"init_gui={int(bool(d.get('init_gui')))}",
            f"disclaimer={int(bool(d.get('disclaimer')))}",
            f"tmplt={int(d.get('tmplt_count', 0))}",
            f"last_tmplt={d.get('last_tmplt', 'none')}",
            f"info_logs={int(bool(d.get('info_logs')))}",
            f"gui_apps={int(bool(d.get('gui_apps')))}",
            f"quicktranlogo={int(bool(d.get('quicktranlogo')))}",
            f"tranlogo_done={int((self.guest_tmp / '.cmu-tranlogo-done').is_file())}",
            f"audio_ready={int((self.guest_tmp / 'dbus' / 'com.xsembedded.service.AudioManagement').is_file())}",
            f"auto_agree={int(bool(d.get('auto_agree')))}",
            f"ws_error={int(bool(d.get('ws_error')))}",
            f"sm_restarts={int(d.get('sm_restarts', 0))}",
        ]
        if self.exec_sock.exists():
            probe_cmd = (
                "o=0; m=0; a=0; d=0; s=0; "
                "for f in /proc/[0-9]*/cmdline; do "
                'c=$(tr "\\0" " " < "$f" 2>/dev/null) || continue; '
                'case "$c" in '
                '*"procs=opera:"*) ;; '
                '*"/jci/opera/opera"*) o=$((o+1));; '
                '*"svcjcimmui.so"*|*"/feature/mmui.so"*) m=$((m+1));; '
                '*"svcjciappsdk.so"*) a=$((a+1));; '
                '*"svcjcidbapi.so"*) d=$((d+1));; '
                '*"svcjciblmsystem.so"*) s=$((s+1));; '
                "esac; done; "
                'printf "procs=opera:%d,mmui:%d,appsdk:%d,dbapi:%d,sys:%d " "$o" "$m" "$a" "$d" "$s"; '
                "/bin/busybox awk 'BEGIN{l0=e0=l1=e1=l2=e2=0} NR>1{"
                'split($2,a,":"); p=a[2]; st=$4; '
                'if(p=="0A8C"){if(st=="0A")l0++; else if(st=="01")e0++} '
                'else if(p=="0AF0"){if(st=="0A")l1++; else if(st=="01")e1++} '
                'else if(p=="0ACE"){if(st=="0A")l2++; else if(st=="01")e2++}} '
                'END{printf "ports=2700:%dL/%dE,2800:%dL/%dE,2766:%dL/%dE",l0,e0,l1,e1,l2,e2}\' '
                "/proc/net/tcp 2>/dev/null"
            )
            try:
                res = self.exec(probe_cmd, timeout=3.0)
                out = res.output.strip()
                if res.returncode == 0 and re.fullmatch(
                    r"procs=[a-z0-9:,]+ ports=[0-9LE:/,]+", out
                ):
                    parts.append(out)
            except Exception:
                parts.append("probe=unavailable")
        return " ".join(parts)

    def start(
        self,
        *,
        wait_home: bool = False,
        home_timeout: float = 45.0,
        preserve_state: bool = False,
        keep_usb: bool = False,
        initial_acc: int = 1,
    ) -> None:
        rootfs_dir, qemu_user, hostgl_bin = self._validate_prereqs()
        self._boot_gen += 1
        self._boot_error = None
        self._threads = []
        self._stop_ev.clear()
        self._home_ev.clear()
        self.disclaimer_sec = None
        self.home_sec = None
        self._t0 = time.monotonic()
        self._prepare_runtime(
            rootfs_dir,
            preserve_state=preserve_state,
            keep_usb=keep_usb,
            initial_acc=initial_acc,
        )
        self._start_syslog_listener()
        self._start_hostgl(hostgl_bin)
        if self.cfg.web_port:
            self._viewer_server, self._viewer_cache = start_viewer_server(
                None,
                None,
                host=self.cfg.web_host,
                port=self.cfg.web_port,
                log_buffer=self._log_ring,
                native_ctrl_sock=str(self.ctrl_sock),
                usb_manager=self.usb,
            )
            print(
                f"[cmu-sim] HTML5 viewer + USB controls: http://{self.cfg.web_host}:{self.cfg.web_port}/",
                flush=True,
            )
        bwrap_cmd = self._build_bwrap_cmd(rootfs_dir, qemu_user)
        self._guest = subprocess.Popen(
            bwrap_cmd,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
        )

        def pump_guest() -> None:
            assert self._guest and self._guest.stdout
            for line in self._guest.stdout:
                s = line.rstrip("\r\n")
                if s:
                    self._record_log(f"[+{time.monotonic() - self._t0:.2f}s] {s}")
                if "CMU_SIM_BOOT stage=sm_cfg_req" in line:
                    src = "/jci/sm/sm.conf"
                    for tok in s.split():
                        if tok.startswith("src="):
                            src = tok[4:]
                            break
                    try:
                        self._handle_sm_cfg_request(src)
                    except Exception as exc:
                        self._boot_error = f"sm_cfg_req failed for {src}: {exc}"
                        self._record_log(f"[+{time.monotonic() - self._t0:.2f}s] [error] {self._boot_error}")
                        print(f"[+{time.monotonic() - self._t0:.2f}s] FATAL: {self._boot_error}", flush=True)
                if (
                    self.cfg.verbose
                    or "CMU_SIM_BOOT" in line
                    or "CMU_LAB_OPERA" in line
                    or line.startswith("bwrap:")
                    or "FATAL" in line
                ):
                    print(f"[+{time.monotonic() - self._t0:.2f}s] {line}", end="", flush=True)

        t_guest = threading.Thread(target=pump_guest, daemon=True)
        t_guest.start()
        self._threads.append(t_guest)

        if wait_home:
            deadline = time.monotonic() + home_timeout
            while time.monotonic() < deadline:
                if self._boot_error:
                    raise RuntimeError(self._boot_error)
                if self._home_ev.is_set():
                    return
                if self._guest.poll() is not None:
                    raise RuntimeError(f"Native guest exited prematurely (rc={self._guest.returncode})")
                if self._hostgl and self._hostgl.poll() is not None:
                    raise RuntimeError(f"cmu-hostgl-native exited prematurely (rc={self._hostgl.returncode})")
                time.sleep(0.1)
            diag = self._format_boot_timeout_diag()
            raise TimeoutError(
                f"Timed out after {home_timeout}s waiting for Mazda Connect Home Screen ({diag})"
            )

    def reboot(
        self,
        *,
        wait_home: bool = True,
        home_timeout: float = 45.0,
        keep_usb: bool = False,
        auto_agree: Optional[bool] = None,
        initial_acc: int = 1,
    ) -> None:
        """Simulate a full CMU reboot, preserving writable rootfs, data_persist, and NVRAM."""
        old_auto = self.cfg.auto_agree
        if auto_agree is not None:
            self.cfg.auto_agree = auto_agree
        try:
            self.stop()
            self.start(
                wait_home=wait_home,
                home_timeout=home_timeout,
                preserve_state=True,
                keep_usb=keep_usb,
                initial_acc=initial_acc,
            )
        finally:
            self.cfg.auto_agree = old_auto

    def stop(self) -> None:
        self._boot_gen += 1
        self._stop_ev.set()
        if self._viewer_cache is not None:
            try:
                self._viewer_cache.stop()
            except Exception:
                pass
            self._viewer_cache = None
        if self._viewer_server is not None:
            try:
                self._viewer_server.shutdown()
                self._viewer_server.server_close()
            except Exception:
                pass
            self._viewer_server = None
        if self._guest and self._guest.poll() is None:
            self._guest.terminate()
            try:
                self._guest.wait(timeout=3.0)
            except subprocess.TimeoutExpired:
                self._guest.kill()
        if self._hostgl and self._hostgl.poll() is None:
            try:
                NativeControlClient(self.ctrl_sock, timeout=1.0).quit()
            except Exception:
                pass
            try:
                self._hostgl.wait(timeout=2.0)
            except subprocess.TimeoutExpired:
                self._hostgl.terminate()
                try:
                    self._hostgl.wait(timeout=2.0)
                except subprocess.TimeoutExpired:
                    self._hostgl.kill()
        if self._xvfb and self._xvfb.poll() is None:
            self._xvfb.terminate()
            try:
                self._xvfb.wait(timeout=2.0)
            except subprocess.TimeoutExpired:
                self._xvfb.kill()
        if self._log_srv:
            try:
                self._log_srv.close()
            except OSError:
                pass
            self._log_srv = None
        for t in self._threads:
            t.join(timeout=1.5)
        self._threads = []

    def run_interactive(self) -> int:
        old_sigint = signal.getsignal(signal.SIGINT)
        old_sigterm = signal.getsignal(signal.SIGTERM)
        signal.signal(signal.SIGINT, lambda *_: self._stop_ev.set())
        signal.signal(signal.SIGTERM, lambda *_: self._stop_ev.set())

        try:
            self.start(wait_home=False)

            if not self.cfg.headless:
                print(
                    "Controls: click/drag = touch | Arrows = tilt | Enter = select | "
                    "Backspace = back | M/N or Scroll = rotate knob | H = Home | F12 = PNG screenshot",
                    flush=True,
                )

            screenshot_saved = False
            deadline = (self._t0 + self.cfg.timeout_sec) if self.cfg.timeout_sec else None
            exit_code = 0

            while not self._stop_ev.is_set():
                if self._hostgl and self._hostgl.poll() is not None:
                    # User closed the native desktop window
                    break
                if self._guest and self._guest.poll() is not None:
                    if self._guest.returncode not in (0, None):
                        exit_code = int(self._guest.returncode)
                    break
                if self.cfg.screenshot_out and not screenshot_saved and self._home_ev.is_set():
                    time.sleep(0.8)
                    rc = NativeControlClient(self.ctrl_sock).screenshot(self.cfg.screenshot_out)
                    print(f"[+{time.monotonic() - self._t0:.2f}s] Saved screenshot -> {self.cfg.screenshot_out} ({rc})", flush=True)
                    screenshot_saved = True
                    if self.cfg.headless:
                        break
                if deadline is not None and time.monotonic() >= deadline:
                    if self.cfg.screenshot_out and not screenshot_saved:
                        try:
                            rc = NativeControlClient(self.ctrl_sock).screenshot(self.cfg.screenshot_out)
                            print(f"[+{time.monotonic() - self._t0:.2f}s] Saved screenshot -> {self.cfg.screenshot_out} ({rc})", flush=True)
                        except Exception:
                            pass
                    break
                time.sleep(0.1)
            return exit_code
        finally:
            self.stop()
            signal.signal(signal.SIGINT, old_sigint)
            signal.signal(signal.SIGTERM, old_sigterm)
