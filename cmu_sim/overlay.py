# SPDX-License-Identifier: AGPL-3.0-or-later
"""Builds the runtime simulator initramfs overlay (Mesa Softpipe, input bridge, lean init, user mods)."""

from __future__ import annotations

import os
import shutil
import subprocess
import xml.etree.ElementTree as ET
from pathlib import Path
from typing import Optional

from .paths import SimPaths

SIM_INIT_TEMPLATE = """#!/bin/sh
BB=/bin/busybox
export PATH=/sbin:/bin:/usr/sbin:/usr/bin:/jci/bin:/jci/scripts
export XDG_RUNTIME_DIR=/tmp
export JCI_HMI_BUS=unix:path=/tmp/dbus_hmi_socket
export JCI_SERVICE_BUS=unix:path=/tmp/dbus_service_socket

$BB mount -t proc proc /proc
$BB mount -t sysfs sysfs /sys
$BB mount -t devtmpfs devtmpfs /dev
$BB mkdir -p /dev/pts /dev/input
$BB mount -t devpts devpts /dev/pts
$BB mount -t tmpfs -o size=96m,nosuid,nodev tmpfs /tmp
$BB mkdir -p /tmp/var/run/dbus /tmp/var/lib/dbus /tmp/var/log/running_log /tmp/mnt/data /tmp/mnt/data_persist /tmp/redirlogs /tmp/dbus
$BB mkfifo -m 600 /tmp/redirlogs/stdout /tmp/redirlogs/stderr 2>/dev/null || true
$BB chmod 1777 /tmp

echo "CMU_SIM_BOOT stage=mounts_done"
if [ -f /proc/deferred_init ]; then
    printf '1' >> /proc/deferred_init 2>/dev/null || true
    echo "CMU_SIM_BOOT stage=deferred_init_done temp=$(cat /sys/devices/virtual/thermal/thermal_zone0/temp 2>/dev/null) trip0=$(cat /sys/devices/virtual/thermal/thermal_zone0/trip_point_0_temp 2>/dev/null)"
fi
/sbin/ifup lo >/dev/null 2>&1 || true

for m in \\
  /lib/modules/3.0.35/kernel/jci/com.jci.cpp.drivers.Log.ko \\
  /lib/modules/3.0.35/kernel/jci/com.jci.cpp.drivers.GpioChip.ko \\
  /lib/modules/3.0.35/kernel/jci/com_jci.ko \\
  /lib/modules/3.0.35/kernel/jci/com_jci_cpp_nvram.ko \\
  /lib/modules/3.0.35/kernel/drivers/input/evdev.ko \\
  /lib/modules/3.0.35/kernel/drivers/input/misc/uinput.ko \\
  /lib/modules/3.0.35/kernel/drivers/spi/spidev.ko \\
  /lib/modules/3.0.35/kernel/drivers/misc/cmu_io.ko \\
  /lib/modules/3.0.35/kernel/drivers/mxc/gpu-viv/galcore.ko; do
    $BB insmod "$m" 2>/dev/null || echo "CMU_SIM_MOD_WARN $m"
done
echo "CMU_SIM_BOOT stage=modules_done"

/opt/cmu-lab-gl/bin/cmu-input-bridge /dev/ttymxc2 >/tmp/input-bridge.log 2>&1 &
if [ -x /opt/cmu-lab-gl/bin/cmu-exec-agent ]; then
    /opt/cmu-lab-gl/bin/cmu-exec-agent /dev/ttymxc3 >/tmp/exec-agent.log 2>&1 &
fi
i=0
while [ ! -f /tmp/cmu-input-ready ] && [ $i -lt 30 ]; do
    $BB usleep 100000
    i=$((i + 1))
done
echo "CMU_SIM_BOOT stage=input_ready $(cat /tmp/cmu-input-ready 2>/dev/null)"

/usr/bin/dbus start >/dev/null 2>&1
. /etc/profile >/dev/null 2>&1 || true
export LD_LIBRARY_PATH="/jci/lib:/usr/lib:/lib"
export JCI_HMI_BUS=unix:path=/tmp/dbus_hmi_socket
export JCI_SERVICE_BUS=unix:path=/tmp/dbus_service_socket
export XDG_RUNTIME_DIR=/tmp
export WAYLAND_IVI_SURFACE_ID=2
echo "CMU_SIM_BOOT stage=dbus_done"

if [ -f /opt/cmu-lab-gl/lib/libcmu-viv2d-fast.so ] && [ -f /etc/cmu-sim-wlxs-cpu2d ]; then
    LD_PRELOAD=/opt/cmu-lab-gl/lib/libcmu-viv2d-fast.so /usr/bin/wayland-viv-compositor >/tmp/compositor.log 2>&1 &
else
    /usr/bin/wayland-viv-compositor >/tmp/compositor.log 2>&1 &
fi
i=0
while [ ! -S /tmp/wayland-0 ] && [ $i -lt 100 ]; do
    $BB usleep 100000
    i=$((i + 1))
done
echo "CMU_SIM_BOOT stage=wayland_ready polls=$i"

nice -n 19 /jci/scripts/jci-log.sh start >/dev/null 2>&1 &
/jci/lvds/lvds_service >/tmp/lvds.log 2>&1 &
echo $! > /tmp/lvds_service.pid
/jci/vim/vim_app >/tmp/vim.log 2>&1 &
echo $! > /tmp/vim_app.pid
nice -n 19 /jci/jci -b=libjci.so -c=com.jci.cpp.common.logging.Logger --args --config=/config/com/jci/cpp/common/logging/Logger.xml &
LD_PRELOAD=/opt/cmu-lab-gl/lib/libcmu-mmui-nowatchdog.so /jci/sm/sm -f /jci/sm/sm.conf -e /tmp/smevents.txt &
echo "CMU_SIM_BOOT stage=sm_launched"

while true; do
    $BB sleep 60
done
"""

OPERA_WRAPPER_TEMPLATE = """#!/bin/sh
if [ -f /opt/cmu-lab-gl/lib/libcmu-fastmem.so ]; then
    export LD_PRELOAD=/opt/cmu-lab-gl/lib/libcmu-fastmem.so
else
    unset LD_PRELOAD
fi
if [ -x /opt/cmu-lab-gl/bin/cmu-hostgl-probe ] && /opt/cmu-lab-gl/bin/cmu-hostgl-probe; then
    export LD_LIBRARY_PATH="/opt/cmu-lab-gl/hostgl:/opt/cmu-lab-gl/lib:/jci/lib:/usr/lib:/lib"
    echo "CMU_LAB_OPERA_GL mode=hostgl" > /dev/console 2>/dev/null || true
else
    export LD_LIBRARY_PATH="/opt/cmu-lab-gl/lib:/jci/lib:/usr/lib:/lib"
    export EGL_PLATFORM=wayland
    export LIBGL_ALWAYS_SOFTWARE=1
    export GALLIUM_DRIVER=softpipe
    export LIBGL_DRIVERS_PATH="/opt/cmu-lab-gl/lib/dri"
fi
export XDG_RUNTIME_DIR="/tmp"
export WAYLAND_DISPLAY="wayland-0"
export FREETYPE_FONT_SET=YES
export OPERA_DIR="/jci/opera/opera_dir"
if [ -d /tmp/opera_home ]; then
    export OPERA_HOME="/tmp/opera_home/"
elif [ ! -w /jci/opera/opera_home ]; then
    /bin/busybox cp -a /jci/opera/opera_home /tmp/opera_home 2>/dev/null || /bin/busybox mkdir -p /tmp/opera_home
    export OPERA_HOME="/tmp/opera_home/"
else
    export OPERA_HOME="/jci/opera/opera_home/"
fi
export OPERA_FONTS="/jci/fonts"
cd /jci/opera
echo "CMU_LAB_OPERA_LAUNCH pid=$$ args=$*" > /dev/console 2>/dev/null || true
(
  i=0
  while [ $i -lt 90 ]; do
    sleep 4
    LD_LIBRARY_PATH=/usr/lib:/lib /usr/bin/ivi-shell -a JCI_OPERA_PRIMARY:255 -f JCI_OPERA_PRIMARY >/dev/null 2>&1 || true
    i=$((i + 1))
  done
) &
exec /jci/opera/opera "$@" --noHWAccel --noWatchdogs >> /dev/console 2>&1
"""


AUDIO_STUB_TEMPLATE = """#!/bin/sh
/bin/busybox mkdir -p /tmp/dbus
# Wait until jciMMUI (:2700=0x0A8C) is listening with an established Opera
# WebSocket and jciAppsdk (:2800=0x0AF0) + jciDbapi (:2766=0x0ACE) are
# listening (bounded 10s).
i=0
while [ $i -lt 50 ]; do
    if /bin/busybox awk '
        NR>1 {
            split($2,a,":"); p=a[2]; st=$4;
            if (p=="0A8C") { if (st=="0A") ml=1; else if (st=="01") me=1; }
            else if (p=="0AF0" && st=="0A") al=1;
            else if (p=="0ACE" && st=="0A") dl=1;
        }
        END { exit !(ml && me && al && dl) }
    ' /proc/net/tcp 2>/dev/null; then
        break
    fi
    /bin/busybox usleep 200000
    i=$((i + 1))
done
# Gate SYSTEM_NormalState (ShowDisclaimer) until Opera has sent
# Global.GetStartupSettings -> jciMMUI has started & finished tranlogo
# (StartIntroAnimation -> FinishIntroAnimation). Otherwise SYSTEM_NormalState
# fires ShowDisclaimer before StartIntroAnimation, which then overwrites
# Disclaimer and strands Opera permanently on IntroAnimation (NoCtrlTmplt1).
i=0
while [ $i -lt 150 ] && [ ! -f /tmp/.cmu-tranlogo-done ]; do
    /bin/busybox usleep 200000
    i=$((i + 1))
done
/bin/busybox sleep 1
echo "CMU_SIM_BOOT stage=audio_ready"
: > /tmp/dbus/com.xsembedded.service.AudioManagement
exec /bin/busybox sleep 999999
"""

TRANLOGO_STUB_TEMPLATE = """#!/bin/sh
/bin/busybox mkdir -p /var/run
/bin/busybox rm -f /tmp/.cmu-tranlogo-done
trap ': > /tmp/.cmu-tranlogo-done; exit 0' TERM INT
: > /var/run/tranlogo_ready_flag
# Hold briefly so Service Manager observes ready_flag (marking tranlogo STARTED
# and delivering TranLogo_Start_cb to jciMMUI) before exit triggers TranLogo_Stop_cb.
/bin/busybox sleep 2
: > /tmp/.cmu-tranlogo-done
echo "CMU_SIM_BOOT stage=tranlogo_done"
exit 0
"""


def build_lean_sm_conf(oem_sm_xml: str, opera_settle_sec: int = 2) -> str:
    """Transform stock sm.conf into a fast 20-service HMI boot graph with Opera readiness gating."""
    root = ET.fromstring(oem_sm_xml)
    sm_srv = root.find("sm_server")
    if sm_srv is not None:
        sm_srv.set("watchdog_enable", "false")
    svcs_el = root.find("services")
    if svcs_el is None:
        raise ValueError("sm.conf missing <services> element")
    svcs_el.set("ping_timeout", "120000")
    svcs_el.set("start_timeout", "240000")
    svcs_el.set("reset_board", "no")

    ET.SubElement(
        svcs_el,
        "service",
        {
            "type": "process",
            "name": "opera_ready_gate",
            "path": "/opt/cmu-lab-gl/bin/cmu-wait-opera",
            "ready_flag": "/tmp/opera_ready_flag",
            "autorun": "yes",
            "reset_board": "no",
            "retry_count": "0",
            "exit_allowed": "yes",
            "started_after_exit_allowed": "yes",
            "args": f"120 /tmp/opera_ready_flag {int(opera_settle_sec)}",
        },
    )

    # Downstream dependent of audio_manager: /jci/sm/sm's SM_StartNeededChildren
    # only clears ready_for_running for un-forked (pid == -1) autorun services.
    # Because lean sm.conf prunes stock audio_manager dependents (jciUSBM, etc.),
    # audio_manager became a leaf node whose ready_flag no longer blocked
    # SM_SERVER_CMD_RUNNING / SYSTEM_NormalState. Keeping one autorun child on
    # audio_manager ensures SM waits for audio_manager's ready_flag (and thus
    # tranlogo completion) before entering SM_STATE_RUNNING / SYSTEM_NormalState.
    ns_gate = ET.SubElement(
        svcs_el,
        "service",
        {
            "type": "process",
            "name": "normal_state_gate",
            "path": "/bin/true",
            "autorun": "yes",
            "reset_board": "no",
            "retry_count": "0",
            "exit_allowed": "yes",
            "started_after_exit_allowed": "yes",
            "args": "",
        },
    )
    ET.SubElement(ns_gate, "dependency", {"type": "service", "value": "audio_manager"})

    svc_map: dict[str, tuple[ET.Element, list[str]]] = {}
    for s in svcs_el.findall("service"):
        name = s.attrib["name"]
        deps = [
            d.attrib["value"]
            for d in s.findall("dependency")
            if d.attrib.get("type") == "service"
        ]
        svc_map[name] = (s, deps)

    if "Opera" in svc_map:
        opera_el = svc_map["Opera"][0]
        for dep in list(opera_el.findall("dependency")):
            opera_el.remove(dep)
        svc_map["Opera"] = (opera_el, [])

    if "jciBLMSettings" in svc_map:
        blm_el = svc_map["jciBLMSettings"][0]
        for dep in list(blm_el.findall("dependency")):
            if dep.attrib.get("value") in ("audio_config", "dsp_config"):
                blm_el.remove(dep)
        svc_map["jciBLMSettings"] = (
            blm_el,
            [d.attrib["value"] for d in blm_el.findall("dependency") if d.attrib.get("type") == "service"],
        )

    if "jciMMUI" in svc_map:
        mmui_el = svc_map["jciMMUI"][0]
        for dep in list(mmui_el.findall("dependency")):
            if dep.attrib.get("value") in ("jciRadio", "jciauxin", "jciCD", "jciBUCPSA"):
                mmui_el.remove(dep)
        ET.SubElement(mmui_el, "dependency", {"type": "service", "value": "opera_ready_gate"})
        svc_map["jciMMUI"] = (
            mmui_el,
            [d.attrib["value"] for d in mmui_el.findall("dependency") if d.attrib.get("type") == "service"],
        )

    keep = {
        "dbus_hmi",
        "dbus_service",
        "lvds_service",
        "vim_app",
        "tranlogo",
        "opera_ready_gate",
        "audio_manager",
        "normal_state_gate",
    }
    stack = ["Opera", "jciMMUI", "system_mazda_my14", "jciNativegui", "jciAppsdk", "jciDbapi", "jciBLMTIME"]
    for oc_name in ("open_connect_settings", "open_connect_nng"):
        if oc_name in svc_map:
            oc_el = svc_map[oc_name][0]
            for dep in list(oc_el.findall("dependency")):
                oc_el.remove(dep)
            ET.SubElement(oc_el, "dependency", {"type": "service", "value": "jciMMUI"})
            svc_map[oc_name] = (oc_el, ["jciMMUI"])
            keep.add(oc_name)
    while stack:
        n = stack.pop()
        if n in keep or n not in svc_map:
            continue
        keep.add(n)
        for d in svc_map[n][1]:
            stack.append(d)

    for name, (el, _) in svc_map.items():
        el.set("reset_board", "no")
        el.set("affinity_mask", "0x03")
        if name == "Opera":
            el.set("path", "/opt/cmu-lab-gl/bin/opera-lab-wrapper.sh")
            el.set("retry_count", "5")
        elif name == "jciMMUI":
            el.set("retry_count", "20")
        elif name == "audio_manager":
            for dep in list(el.findall("dependency")):
                el.remove(dep)
            # Start immediately after jciMMUI finishes initializing so jciMMUI is
            # already subscribed when ServiceManager emits SM_SERVER_CMD_RUNNING
            # and system_mazda_my14 transitions into SYSTEM_NormalState (~75s cold boot!).
            ET.SubElement(el, "dependency", {"type": "service", "value": "jciMMUI"})
            el.set("type", "process")
            el.set("path", "/opt/cmu-lab-gl/bin/cmu-audio-stub.sh")
            el.set("args", "")
            el.set("autorun", "yes")
            continue
        elif name == "system_mazda_my14":
            el.set("args", "--lvds_timeout=300 --audio_timeout=300 --tau_timeout=300 --save_timeout=60000 --hub_type=1")
            el.set("retry_count", "10")
        elif name in ("jciBLMSettings", "jciAppsdk", "jciDbapi", "jciBLMTIME"):
            el.set("retry_count", "10")
        elif name == "tranlogo":
            el.set("path", "/opt/cmu-lab-gl/bin/cmu-tranlogo-stub.sh")
            el.set("args", "")
            el.set("autorun", "no")
            el.set("retry_count", "0")
            el.set("exit_allowed", "yes")
            el.set("started_after_exit_allowed", "no")
            el.set("ready_flag", "/var/run/tranlogo_ready_flag")
            continue
        if name not in keep:
            el.set("autorun", "no")

    return '<?xml version="1.0" encoding="UTF-8"?>\n' + ET.tostring(root, encoding="unicode")


def patch_compositor_conf(oem_conf: str) -> str:
    """Enable initial visibility and attach simulator uinput touch + keyboard devices."""
    out = oem_conf.replace("initial-visibility = hide", "initial-visibility = show", 1)
    out = out.replace(
        "input = /dev/input/filtered-keyboard0, /dev/input/filtered-mouse0, /dev/input/filtered-touchscreen0",
        "input = /dev/input/sim-kbd0, /dev/input/sim-touch0, /dev/input/filtered-keyboard0, /dev/input/filtered-mouse0, /dev/input/filtered-touchscreen0",
        1,
    )
    return out


def assemble_run_initrd(
    paths: SimPaths,
    run_dir: Path,
    *,
    mod_dir: Optional[Path] = None,
    opera_settle_sec: int = 2,
) -> Path:
    """Build run_dir/initramfs.cpio by concatenating base cpio + runtime overlay (+ optional mod_dir)."""
    if not paths.base_cpio.is_file():
        raise FileNotFoundError(
            f"Imported firmware cache not found at {paths.base_cpio}. "
            "Run `cmu-sim import --rootfs <dir> --kernel <zImage>` first."
        )
    mesa_lib = paths.mesa_stage / "lib"
    mesa_bin = paths.mesa_stage / "bin"
    if not (mesa_lib / "dri/swrast_dri.so").is_file():
        raise FileNotFoundError(
            f"Mesa Softpipe libs not found in {mesa_lib}. Run `cmu-sim build-mesa` first."
        )
    if not (mesa_lib / "libcmu-mmui-nowatchdog.so").is_file():
        raise FileNotFoundError(
            f"Missing guest helper library: {mesa_lib / 'libcmu-mmui-nowatchdog.so'}. "
            "Run `cmu-sim build-mesa` first."
        )

    ov = run_dir / "overlay"
    if ov.exists():
        shutil.rmtree(ov)
    for rel in (
        "opt/cmu-lab-gl/lib/dri",
        "opt/cmu-lab-gl/bin",
        "etc/wayland",
        "jci/sm",
    ):
        (ov / rel).mkdir(parents=True, exist_ok=True)

    dst_lib = ov / "opt/cmu-lab-gl/lib"
    for entry in mesa_lib.iterdir():
        if ".so" not in entry.name:
            continue
        dst = dst_lib / entry.name
        if entry.is_symlink():
            os.symlink(os.readlink(entry), dst)
        elif entry.is_file():
            shutil.copy2(entry, dst)
    shutil.copy2(mesa_lib / "dri/swrast_dri.so", dst_lib / "dri/swrast_dri.so")

    for helper in ("cmu-input-bridge", "cmu-wait-opera"):
        src = mesa_bin / helper
        if not src.is_file():
            raise FileNotFoundError(f"Missing guest helper binary: {src}")
        dst = ov / "opt/cmu-lab-gl/bin" / helper
        shutil.copy2(src, dst)
        dst.chmod(0o755)
    exec_agent = mesa_bin / "cmu-exec-agent"
    if exec_agent.is_file():
        dst = ov / "opt/cmu-lab-gl/bin/cmu-exec-agent"
        shutil.copy2(exec_agent, dst)
        dst.chmod(0o755)
    hostgl_probe = mesa_bin / "cmu-hostgl-probe"
    if hostgl_probe.is_file():
        dst = ov / "opt/cmu-lab-gl/bin/cmu-hostgl-probe"
        shutil.copy2(hostgl_probe, dst)
        dst.chmod(0o755)
    hostgl_src = paths.mesa_stage / "hostgl"
    if hostgl_src.is_dir():
        hostgl_dst = ov / "opt/cmu-lab-gl/hostgl"
        hostgl_dst.mkdir(parents=True, exist_ok=True)
        for entry in hostgl_src.iterdir():
            if entry.is_file():
                shutil.copy2(entry, hostgl_dst / entry.name)

    sim_init = ov / "cmu-sim-init"
    sim_init.write_text(SIM_INIT_TEMPLATE)
    sim_init.chmod(0o755)

    # Only enable libcmu-viv2d-fast.so LD_PRELOAD when libwlxs-viv-output.so uses CPU-mapped addresses.
    wlxs_cpu2d = True
    if paths.firmware_manifest.is_file():
        try:
            import json
            mf = json.loads(paths.firmware_manifest.read_text())
            wlxs_cpu2d = bool(mf.get("wlxs_cpu2d_derived", False))
        except Exception:
            wlxs_cpu2d = False
    if wlxs_cpu2d:
        (ov / "etc/cmu-sim-wlxs-cpu2d").write_text("1\n")

    wrapper = ov / "opt/cmu-lab-gl/bin/opera-lab-wrapper.sh"
    wrapper.write_text(OPERA_WRAPPER_TEMPLATE)
    wrapper.chmod(0o755)

    audio_stub = ov / "opt/cmu-lab-gl/bin/cmu-audio-stub.sh"
    audio_stub.write_text(AUDIO_STUB_TEMPLATE)
    audio_stub.chmod(0o755)

    tranlogo_stub = ov / "opt/cmu-lab-gl/bin/cmu-tranlogo-stub.sh"
    tranlogo_stub.write_text(TRANLOGO_STUB_TEMPLATE)
    tranlogo_stub.chmod(0o755)

    (ov / "etc/wayland/compositor.conf").write_text(
        patch_compositor_conf(paths.compositor_conf.read_text())
    )
    (ov / "jci/sm/sm.conf").write_text(
        build_lean_sm_conf(paths.sm_conf.read_text(), opera_settle_sec=opera_settle_sec)
    )

    if mod_dir is not None:
        if not mod_dir.is_dir():
            raise FileNotFoundError(f"--mod-dir not found: {mod_dir}")
        subprocess.check_call(["cp", "-a", f"{mod_dir}/.", str(ov)])

    overlay_cpio = run_dir / "overlay.cpio"
    rel_paths = [
        p.relative_to(ov).as_posix()
        for p in sorted(ov.rglob("*"))
    ]
    with overlay_cpio.open("wb") as out_f:
        cpio_proc = subprocess.Popen(
            ["cpio", "-o", "-H", "newc", "--quiet"],
            cwd=ov,
            stdin=subprocess.PIPE,
            stdout=out_f,
        )
        assert cpio_proc.stdin is not None
        cpio_proc.stdin.write(("\n".join(rel_paths) + "\n").encode("utf-8"))
        cpio_proc.stdin.close()
        if cpio_proc.wait() != 0:
            raise RuntimeError(f"cpio failed building overlay.cpio (rc={cpio_proc.returncode})")

    initrd_out = run_dir / "initramfs.cpio"
    with initrd_out.open("wb") as out_f:
        for part in (paths.base_cpio, overlay_cpio):
            with part.open("rb") as in_f:
                shutil.copyfileobj(in_f, out_f, 4 * 1024 * 1024)
    return initrd_out
