# SPDX-License-Identifier: AGPL-3.0-or-later
"""BYO-firmware importer: prepares a pruned uncompressed base initramfs from user-supplied CMU firmware.

Zero OEM binaries or URLs are distributed with open-connect-sim. Users supply
their own legally obtained extracted CMU rootfs directory (plus kernel zImage)
via `cmu-sim import --rootfs <dir> --kernel <zImage>`.
"""

from __future__ import annotations

import hashlib
import json
import os
import shutil
import struct
import subprocess
import tempfile
from pathlib import Path
from typing import Iterable, Optional

from .paths import SimPaths

# Large non-HMI directories safely pruned from the uncompressed initramfs cache
# (~107 MiB saved -> ~2s kernel unpack instead of ~32s gzip decompress).
PRUNE_DIRS = (
    "jci/nng",
    "jci/vr",
    "jci/vui",
    "jci/opera/DEMO",
    "jci/gui/common/images/intro",
    "jci/gui/apps/emnavi",
    "jci/gui/apps/vdt",
    "jci/gui/apps/ecoenergy",
    "jci/gui/apps/hdtrafficimage",
    "jci/gui/apps/siriusxm",
    "jci/gui/apps/satradio",
    "jci/gui/apps/stitcher",
    "jci/gui/apps/aharadio",
    "jci/gui/apps/pandora",
    "jci/gui/apps/dab",
    "usr/lib/gstreamer-0.10",
    "usr/share/locale",
    "usr/share/zoneinfo",
    "usr/share/doc",
    "usr/share/man",
)

# Deterministic 7-word CPU-memory mapping patch for software-2D compositor output
# on known CMU 70.00.100A / 59.x libwlxs-viv-output.so (verified by exact SHA-256).
WLXS_KNOWN_ORIGINAL_SHA256 = "36c5ea2425ce4f3a018dc4c84fa457ca9865e28b12bc71a1fffd3eb325eefb89"
WLXS_KNOWN_ORIGINAL_SIZE = 36808
WLXS_CPU2D_PATCHES = (
    (0x2BC0, 0xE3A0103C, 0xE3A01048),  # imported-buffer calloc 60 -> 72
    (0x3E60, 0xE3A0103C, 0xE3A01048),  # allocated-buffer calloc 60 -> 72
    (0x40A8, 0xE3A0103C, 0xE3A01048),  # framebuffer-wrapper calloc 60 -> 72
    (0x3200, 0xE1A02004, 0xE2862020),  # Lock Memory[3] = buffer + 60
    (0x4340, 0xE1A02006, 0xE284203C),  # framebuffer initial Lock Memory[3] = buffer + 60
    (0x3558, 0xE594101C, 0xE594103C),  # SetTarget input = cached CPU Memory[0]
    (0x3984, 0xE594101C, 0xE594103C),  # SetColorSource input = cached CPU Memory[0]
)


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while chunk := f.read(1024 * 1024):
            h.update(chunk)
    return h.hexdigest()


def derive_wlxs_cpu2d(raw: bytes) -> Optional[bytes]:
    """Apply the 7-word software-2D CPU memory fix if raw matches the known SHA-256."""
    if len(raw) != WLXS_KNOWN_ORIGINAL_SIZE:
        return None
    if hashlib.sha256(raw).hexdigest() != WLXS_KNOWN_ORIGINAL_SHA256:
        return None
    out = bytearray(raw)
    for off, old, new in WLXS_CPU2D_PATCHES:
        if struct.unpack_from("<I", raw, off)[0] != old:
            return None
        struct.pack_into("<I", out, off, new)
    return bytes(out)


def _prune_tree(root: Path, prune_dirs: Iterable[str]) -> int:
    removed_bytes = 0
    for rel in prune_dirs:
        target = root / rel
        if not target.exists():
            continue
        if target.is_dir() and not target.is_symlink():
            for p in target.rglob("*"):
                if p.is_file() and not p.is_symlink():
                    try:
                        removed_bytes += p.stat().st_size
                    except OSError:
                        pass
            shutil.rmtree(target, ignore_errors=True)
        else:
            try:
                target.unlink()
            except OSError:
                pass
    return removed_bytes


def import_firmware(
    paths: SimPaths,
    *,
    rootfs_dir: Optional[Path] = None,
    initramfs_gz: Optional[Path] = None,
    kernel: Path,
    extra_prune: Iterable[str] = (),
) -> dict:
    """Import user-provided CMU firmware into local cache as an uncompressed pruned cpio.

    Never modifies the input rootfs or initramfs files.
    """
    if (rootfs_dir is None) == (initramfs_gz is None):
        raise ValueError("Provide exactly one of --rootfs or --initramfs-gz")
    if not kernel.is_file():
        raise FileNotFoundError(f"Kernel zImage not found: {kernel}")

    paths.ensure_dirs()
    shutil.copy2(kernel, paths.kernel)

    with tempfile.TemporaryDirectory(prefix="cmu-sim-import-", dir=paths.state_dir) as tmp:
        stage = Path(tmp) / "rootfs"
        stage.mkdir()

        if initramfs_gz is not None:
            if not initramfs_gz.is_file():
                raise FileNotFoundError(f"Initramfs archive not found: {initramfs_gz}")
            gz_proc = subprocess.Popen(
                ["gzip", "-dc", str(initramfs_gz)],
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
            )
            assert gz_proc.stdout is not None
            cpio_proc = subprocess.Popen(
                ["cpio", "-idmu", "--no-absolute-filenames", "--quiet"],
                stdin=gz_proc.stdout,
                cwd=stage,
            )
            gz_proc.stdout.close()
            cpio_rc = cpio_proc.wait()
            _, gz_err = gz_proc.communicate()
            if gz_proc.returncode != 0:
                raise RuntimeError(
                    f"Failed to decompress {initramfs_gz} (gzip rc={gz_proc.returncode}): "
                    f"{gz_err.decode('utf-8', 'replace').strip()}"
                )
            if cpio_rc not in (0, 2):
                raise RuntimeError(f"Failed to unpack {initramfs_gz} (cpio rc={cpio_rc})")
        else:
            assert rootfs_dir is not None
            if not rootfs_dir.is_dir():
                raise FileNotFoundError(f"Rootfs directory not found: {rootfs_dir}")
            # Copy preserving symlinks and permissions without mutating source
            subprocess.check_call(
                ["cp", "-a", f"{rootfs_dir}/.", str(stage)],
            )

        # Ensure essential volatile mountpoints/symlinks exist
        for d in ("proc", "sys", "dev", "tmp", "mnt", "var", "data", "data_persist"):
            p = stage / d
            if not p.exists() and not p.is_symlink():
                p.mkdir(parents=True, exist_ok=True)

        # Save original compositor.conf and sm.conf templates before overlay generation
        comp_src = stage / "etc/wayland/compositor.conf"
        sm_src = stage / "jci/sm/sm.conf"
        if not comp_src.is_file() or not sm_src.is_file():
            raise RuntimeError(
                "Input rootfs does not look like a Mazda Connect CMU rootfs "
                "(missing etc/wayland/compositor.conf or jci/sm/sm.conf)"
            )
        shutil.copy2(comp_src, paths.compositor_conf)
        shutil.copy2(sm_src, paths.sm_conf)

        # Apply software-2D CPU memory patch to local staged copy of libwlxs-viv-output.so if needed
        wlxs_path = stage / "usr/lib/libwlxs-viv-output.so"
        wlxs_patched = False
        if wlxs_path.is_file():
            raw = wlxs_path.read_bytes()
            derived = derive_wlxs_cpu2d(raw)
            if derived is not None:
                wlxs_path.write_bytes(derived)
                wlxs_patched = True

        # Prune heavy non-HMI directories for fast ~2s kernel unpack
        pruned_bytes = _prune_tree(stage, [*PRUNE_DIRS, *extra_prune])

        # Pack uncompressed newc cpio (Linux initramfs unpacks raw cpio ~15x faster under TCG)
        tmp_cpio = paths.firmware_dir / "base-hmi-uncompressed.cpio.tmp"
        with tmp_cpio.open("wb") as out_f:
            find_proc = subprocess.Popen(["find", "."], cwd=stage, stdout=subprocess.PIPE)
            assert find_proc.stdout is not None
            cpio_proc = subprocess.Popen(
                ["cpio", "-o", "-H", "newc", "--quiet"],
                cwd=stage,
                stdin=find_proc.stdout,
                stdout=out_f,
            )
            find_proc.stdout.close()
            cpio_rc = cpio_proc.wait()
            find_rc = find_proc.wait()
            if find_rc != 0 or cpio_rc != 0:
                raise RuntimeError(f"Failed to pack cpio (find={find_rc}, cpio={cpio_rc})")
        os.replace(tmp_cpio, paths.base_cpio)

    manifest = {
        "format": "open-connect-sim-firmware-v1",
        "kernel_sha256": sha256_file(paths.kernel),
        "base_cpio_bytes": paths.base_cpio.stat().st_size,
        "pruned_bytes": pruned_bytes,
        "wlxs_cpu2d_derived": wlxs_patched,
    }
    paths.firmware_manifest.write_text(json.dumps(manifest, indent=2) + "\n")
    return manifest
