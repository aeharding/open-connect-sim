# SPDX-License-Identifier: AGPL-3.0-or-later
"""Workspace, cache, and build artifact path resolution for open-connect-sim."""

from __future__ import annotations

import os
from dataclasses import dataclass
from pathlib import Path


def repo_root() -> Path:
    return Path(__file__).resolve().parent.parent


def default_state_dir() -> Path:
    env = os.environ.get("CMU_SIM_HOME")
    if env:
        return Path(env).expanduser().resolve()
    xdg = os.environ.get("XDG_CACHE_HOME")
    base = Path(xdg).expanduser() if xdg else Path.home() / ".cache"
    return (base / "open-connect-sim").resolve()


@dataclass(frozen=True)
class SimPaths:
    state_dir: Path

    @property
    def firmware_dir(self) -> Path:
        return self.state_dir / "firmware"

    @property
    def base_cpio(self) -> Path:
        return self.firmware_dir / "base-hmi-uncompressed.cpio"

    @property
    def rootfs_dir(self) -> Path:
        return self.firmware_dir / "rootfs"

    @property
    def kernel(self) -> Path:
        return self.firmware_dir / "zImage"

    @property
    def compositor_conf(self) -> Path:
        return self.firmware_dir / "compositor.conf"

    @property
    def sm_conf(self) -> Path:
        return self.firmware_dir / "sm.conf"

    @property
    def firmware_manifest(self) -> Path:
        return self.firmware_dir / "manifest.json"

    @property
    def mesa_stage(self) -> Path:
        return self.state_dir / "mesa" / "stage" / "opt" / "cmu-lab-gl"

    @property
    def qemu_bin(self) -> Path:
        env = os.environ.get("CMU_SIM_QEMU")
        if env:
            return Path(env).expanduser().resolve()
        return self.state_dir / "qemu" / "qemu-system-arm"

    @property
    def qemu_user_bin(self) -> Path:
        env = os.environ.get("CMU_SIM_QEMU_USER")
        if env:
            return Path(env).expanduser().resolve()
        return self.state_dir / "qemu" / "qemu-arm"

    @property
    def hostgl_bin(self) -> Path:
        env = os.environ.get("CMU_SIM_HOSTGL")
        if env:
            return Path(env).expanduser().resolve()
        return self.state_dir / "host" / "cmu-hostgl-native"

    @property
    def qemu_data_dir(self) -> Path:
        env = os.environ.get("CMU_SIM_QEMU_DATA")
        if env:
            return Path(env).expanduser().resolve()
        return self.state_dir / "qemu" / "data"

    @property
    def snapshots_dir(self) -> Path:
        return self.state_dir / "snapshots"

    @property
    def runs_dir(self) -> Path:
        return self.state_dir / "runs"

    def ensure_dirs(self) -> None:
        for d in (
            self.state_dir,
            self.firmware_dir,
            self.snapshots_dir,
            self.runs_dir,
        ):
            d.mkdir(parents=True, exist_ok=True)
