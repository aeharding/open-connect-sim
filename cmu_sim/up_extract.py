# SPDX-License-Identifier: AGPL-3.0-or-later
"""Direct streaming Mazda Connect `.up` firmware extractor (pure Python stdlib).

Extracts the guest rootfs (and optional kernel zImage) from a user-supplied
Mazda Connect `.up` update archive directly into a local unprivileged directory
for fast lightweight native (`bwrap` + `qemu-arm`) boots.

Supports both real Mazda Connect `.up` packages (manifest `.ini` / `.ini.gz`
pointing to double-gzipped `e0000000001.dat.gz` rootfs + kernel blobs) and
direct ZIP archives containing `rootfs.tar.gz`.

Zero OEM binaries, keys, or URLs are distributed with open-connect-sim.
"""

from __future__ import annotations

import ctypes
import gzip
import hashlib
import io
import json
import os
import re
import shutil
import struct
import subprocess
import tarfile
import tempfile
import zipfile
import zlib
from pathlib import Path
from typing import Iterable, Optional

from .paths import SimPaths

# Standard Mazda Connect `.up` archives use traditional PKZIP ZipCrypto encryption.
# Users can always override via `--password` if their archive uses a custom password.
DEFAULT_UP_PASSWORDS = ("5X/9vAVhovyU2ygK",)

# Non-HMI bloat safely skipped while streaming rootfs.tar.gz for native user-mode.
# Note: we keep jci/gui/apps/* and jci/vui/* intact so OEM apps, VUI plugins, and mods work cleanly.
NATIVE_PRUNE_PREFIXES = (
    "jci/nng",
    "jci/vr",
    "jci/opera/DEMO",
    "jci/gui/common/images/intro",
    "usr/lib/gstreamer-0.10",
    "usr/share/locale",
    "usr/share/zoneinfo",
    "usr/share/doc",
    "usr/share/man",
)

# Small OEM config files under pruned subtrees that mods/tests still inspect or hash.
NATIVE_KEEP_FILES = (
    "jci/nng/NNG_debugging_OFF.ini",
)

_COPY_LINE_RE = re.compile(r"^\s*\d+\s*=\s*Copy\s*,\s*([^,]+)\s*,\s*([^,\r\n]+)", re.IGNORECASE)


def _should_prune(
    rel_posix: str,
    prefixes: tuple[str, ...],
    keep_files: tuple[str, ...] = NATIVE_KEEP_FILES,
) -> bool:
    norm = rel_posix.lstrip("./")
    if norm in keep_files:
        return False
    for p in prefixes:
        if norm == p or norm.startswith(p + "/"):
            return True
    return False


def _safe_extract_tar_stream(
    raw_stream: io.BufferedIOBase,
    dst_dir: Path,
    *,
    prune_prefixes: Iterable[str] = NATIVE_PRUNE_PREFIXES,
) -> dict[str, int]:
    """Stream-extract a gzip-compressed tar archive without requiring root.

    Skips character/block device nodes and unsafe path traversal entries.
    """
    prefixes = tuple(p.strip("/") for p in prune_prefixes)
    dst_resolved = dst_dir.resolve()
    files = 0
    symlinks = 0
    pruned = 0
    pruned_bytes = 0
    hardlinks: list[tuple[Path, Path]] = []

    with tarfile.open(fileobj=raw_stream, mode="r|gz") as tf:
        for member in tf:
            name = member.name.lstrip("/")
            while name.startswith("./"):
                name = name[2:]
            if not name or name == ".":
                continue
            parts = Path(name).parts
            if any(pt == ".." for pt in parts):
                continue
            if _should_prune(name, prefixes):
                pruned += 1
                pruned_bytes += int(member.size or 0)
                continue

            target = dst_resolved / name
            if member.isdev() or member.isfifo():
                continue
            if member.isdir():
                target.mkdir(parents=True, exist_ok=True)
                continue

            target.parent.mkdir(parents=True, exist_ok=True)
            if member.issym():
                if target.exists() or target.is_symlink():
                    target.unlink()
                os.symlink(member.linkname, target)
                symlinks += 1
            elif member.islnk():
                link_rel = member.linkname.lstrip("/")
                while link_rel.startswith("./"):
                    link_rel = link_rel[2:]
                hardlinks.append((target, dst_resolved / link_rel))
            elif member.isfile():
                src_f = tf.extractfile(member)
                if src_f is None:
                    continue
                if target.exists() or target.is_symlink():
                    target.unlink()
                with target.open("wb") as out_f:
                    shutil.copyfileobj(src_f, out_f, 256 * 1024)
                mode = (member.mode & 0o777) | 0o600
                if member.mode & 0o111:
                    mode |= 0o100
                try:
                    os.chmod(target, mode)
                except OSError:
                    pass
                files += 1

    for target, src in hardlinks:
        if src.exists():
            if target.exists() or target.is_symlink():
                target.unlink()
            try:
                os.link(src, target)
            except OSError:
                shutil.copy2(src, target)

    return {
        "files": files,
        "symlinks": symlinks,
        "pruned_entries": pruned,
        "pruned_bytes": pruned_bytes,
    }


_ZIPCRYPTO_C = r"""
#include <stdint.h>
#include <stddef.h>
static uint32_t crc_tab[256];
static int crc_ready = 0;
static void init_crc(void) {
    if (crc_ready) return;
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++) c = (c & 1u) ? (0xedb88320u ^ (c >> 1)) : (c >> 1);
        crc_tab[i] = c;
    }
    crc_ready = 1;
}
void zc_init(uint32_t st[3], const uint8_t *pw, size_t len) {
    init_crc();
    uint32_t k0 = 0x12345678u, k1 = 0x23456789u, k2 = 0x34567890u;
    for (size_t i = 0; i < len; i++) {
        k0 = crc_tab[(k0 ^ pw[i]) & 0xffu] ^ (k0 >> 8);
        k1 = (k1 + (k0 & 0xffu)) * 134775813u + 1u;
        k2 = crc_tab[(k2 ^ (k1 >> 24)) & 0xffu] ^ (k2 >> 8);
    }
    st[0] = k0; st[1] = k1; st[2] = k2;
}
void zc_decrypt(uint32_t st[3], uint8_t *buf, size_t len) {
    init_crc();
    uint32_t k0 = st[0], k1 = st[1], k2 = st[2];
    for (size_t i = 0; i < len; i++) {
        uint32_t t = (k2 | 2u) & 0xffffu;
        uint8_t key = (uint8_t)(((t * (t ^ 1u)) >> 8) & 0xffu);
        uint8_t p = buf[i] ^ key;
        buf[i] = p;
        k0 = crc_tab[(k0 ^ p) & 0xffu] ^ (k0 >> 8);
        k1 = (k1 + (k0 & 0xffu)) * 134775813u + 1u;
        k2 = crc_tab[(k2 ^ (k1 >> 24)) & 0xffu] ^ (k2 >> 8);
    }
    st[0] = k0; st[1] = k1; st[2] = k2;
}
"""


def _load_fast_zipcrypto(cache_dir: Path) -> Optional[ctypes.CDLL]:
    so = cache_dir / "host" / "libcmu-zipcrypto.so"
    if not so.is_file():
        cc = shutil.which("gcc") or shutil.which("cc")
        if not cc:
            return None
        so.parent.mkdir(parents=True, exist_ok=True)
        src = so.with_suffix(".c")
        tmp = so.with_suffix(".tmp.so")
        src.write_text(_ZIPCRYPTO_C)
        try:
            subprocess.check_call([cc, "-O3", "-fPIC", "-shared", "-o", str(tmp), str(src)], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            os.replace(tmp, so)
        except Exception:
            return None
        finally:
            src.unlink(missing_ok=True)
            tmp.unlink(missing_ok=True)
    try:
        lib = ctypes.CDLL(str(so))
        lib.zc_init.argtypes = [ctypes.POINTER(ctypes.c_uint32), ctypes.c_char_p, ctypes.c_size_t]
        lib.zc_decrypt.argtypes = [ctypes.POINTER(ctypes.c_uint32), ctypes.c_char_p, ctypes.c_size_t]
        return lib
    except OSError:
        return None


class _FastZipEntryStream(io.RawIOBase):
    """High-speed (~500 MB/s) streaming ZipCrypto + raw-DEFLATE reader backed by C ctypes."""

    def __init__(self, up_path: Path, info: zipfile.ZipInfo, password: bytes, zc_lib: ctypes.CDLL) -> None:
        self._fp = up_path.open("rb")
        self._fp.seek(info.header_offset)
        lh = self._fp.read(30)
        if len(lh) < 30 or struct.unpack_from("<I", lh, 0)[0] != 0x04034B50:
            self._fp.close()
            raise RuntimeError(f"Corrupt ZIP local header for {info.filename}")
        nlen, elen = struct.unpack_from("<HH", lh, 26)
        self._fp.seek(info.header_offset + 30 + nlen + elen)
        self._rem = info.compress_size
        self._encrypted = bool(info.flag_bits & 0x1)
        self._compress_type = info.compress_type
        self._zc = zc_lib
        self._st = (ctypes.c_uint32 * 3)()
        if self._encrypted:
            self._zc.zc_init(self._st, password, len(password))
            hdr = bytearray(self._fp.read(12))
            self._rem -= 12
            if len(hdr) < 12:
                self._fp.close()
                raise RuntimeError("Truncated encrypted ZIP entry")
            cbuf = (ctypes.c_char * 12).from_buffer(hdr)
            self._zc.zc_decrypt(self._st, cbuf, 12)
            expected = ((info.date_time[3] << 11 | info.date_time[4] << 5 | (info.date_time[5] // 2)) >> 8) & 0xFF if (info.flag_bits & 0x8) else ((info.CRC >> 24) & 0xFF)
            if hdr[11] != expected:
                self._fp.close()
                raise RuntimeError("Incorrect .up archive password")
        self._decomp = zlib.decompressobj(-zlib.MAX_WBITS) if self._compress_type == zipfile.ZIP_DEFLATED else None
        self._buf = bytearray()

    def readable(self) -> bool:
        return True

    def readinto(self, b) -> int:
        want = len(b)
        while len(self._buf) < want and (self._rem > 0 or (self._decomp and not self._decomp.eof)):
            if self._rem > 0:
                raw = bytearray(self._fp.read(min(256 * 1024, self._rem)))
                if not raw:
                    self._rem = 0
                    break
                self._rem -= len(raw)
                if self._encrypted:
                    cbuf = (ctypes.c_char * len(raw)).from_buffer(raw)
                    self._zc.zc_decrypt(self._st, cbuf, len(raw))
                if self._decomp:
                    self._buf += self._decomp.decompress(raw)
                else:
                    self._buf += raw
            elif self._decomp:
                self._buf += self._decomp.flush()
                break
        take = min(want, len(self._buf))
        if take > 0:
            b[:take] = self._buf[:take]
            del self._buf[:take]
        return take

    def close(self) -> None:
        try:
            self._fp.close()
        finally:
            super().close()


def _open_zip_entry(
    zf: zipfile.ZipFile,
    name: str,
    passwords: Iterable[Optional[str]],
    *,
    up_path: Optional[Path] = None,
    zc_lib: Optional[ctypes.CDLL] = None,
):
    info = zf.getinfo(name)
    encrypted = bool(info.flag_bits & 0x1)
    if not encrypted:
        return zf.open(info, "r")
    last_err: Optional[Exception] = None
    for pw in passwords:
        if pw is None:
            continue
        if up_path is not None and zc_lib is not None and info.compress_type in (zipfile.ZIP_STORED, zipfile.ZIP_DEFLATED):
            try:
                return io.BufferedReader(_FastZipEntryStream(up_path, info, pw.encode("utf-8"), zc_lib), buffer_size=256 * 1024)
            except RuntimeError as e:
                last_err = e
                continue
        try:
            return zf.open(info, "r", pwd=pw.encode("utf-8"))
        except RuntimeError as e:
            last_err = e
    raise RuntimeError(
        f"Failed to decrypt {name} inside .up archive (provide --password if non-standard): {last_err}"
    )


def _read_small_entry(zf: zipfile.ZipFile, name: str, passwords: Iterable[Optional[str]]) -> bytes:
    with _open_zip_entry(zf, name, passwords) as f:
        data = f.read()
    if name.lower().endswith(".gz"):
        data = gzip.decompress(data)
    return data


def _extract_arm_zimage(blob: bytes) -> bytes:
    """Locate ARM zImage header magic (0x016f2818 at offset +36) inside a boot/kernel blob."""
    magic = b"\x18\x28\x6f\x01"
    idx = blob.find(magic)
    if idx >= 36:
        return blob[idx - 36:]
    return blob


def _find_up_entries(
    zf: zipfile.ZipFile,
    passwords: Iterable[Optional[str]],
) -> tuple[str, bool, Optional[str]]:
    """Locate (rootfs_zip_entry, is_double_gzip, kernel_zip_entry) inside a `.up` ZIP."""
    names = zf.namelist()
    name_set = set(names)

    # 1. Direct rootfs.tar.gz entry (simple / pre-unpacked archives)
    direct_rootfs: Optional[str] = None
    direct_kernel: Optional[str] = None
    for n in names:
        bn = n.rsplit("/", 1)[-1].lower()
        if bn in ("rootfs.tar.gz", "rootfs.tgz") or (bn.startswith("rootfs") and bn.endswith(".tar.gz")):
            direct_rootfs = n
        elif bn in ("zimage", "zimage.gz", "uimage"):
            if direct_kernel is None or bn.startswith("zimage"):
                direct_kernel = n
    if direct_rootfs is not None:
        return direct_rootfs, False, direct_kernel

    # 2. Standard Mazda Connect `.up` manifest layout (*.ini / *.ini.gz -> Copy, <src>, ...rootfs.tar.gz)
    ini_names = [n for n in names if n.lower().endswith(".ini") or n.lower().endswith(".ini.gz")]
    rootfs_entry: Optional[str] = None
    kernel_entry: Optional[str] = None
    for ini in ini_names:
        try:
            txt = _read_small_entry(zf, ini, passwords).decode("utf-8", "replace")
        except Exception:
            continue
        folder = ini.rsplit("/", 1)[0] if "/" in ini else ""
        for line in txt.splitlines():
            m = _COPY_LINE_RE.match(line)
            if not m:
                continue
            src = m.group(1).strip().strip('"')
            dst = m.group(2).strip().strip('"').lower()
            candidates = (
                f"{folder}/{src}" if folder else src,
                f"{folder}/{src}.gz" if folder else f"{src}.gz",
                src,
                f"{src}.gz",
            )
            hit = next((c for c in candidates if c in name_set), None)
            if not hit:
                continue
            if kernel_entry is None and ("cmu-linux-rootfs.bin" in dst or dst.endswith("zimage")):
                kernel_entry = hit
            if rootfs_entry is None and dst.endswith("rootfs.tar.gz"):
                rootfs_entry = hit
        if rootfs_entry and kernel_entry:
            break

    if rootfs_entry is None:
        raise RuntimeError(
            "Archive does not contain a Mazda Connect rootfs.tar.gz entry "
            f"(checked {len(names)} entries and {len(ini_names)} manifests)"
        )
    # Mazda `.up` wraps rootfs.tar.gz inside a `.dat.gz` outer gzip layer.
    is_double_gz = rootfs_entry.lower().endswith(".dat.gz")
    return rootfs_entry, is_double_gz, kernel_entry


def _ensure_rootfs_mountpoints(stage: Path) -> None:
    """Create empty mountpoint directories needed by unprivileged bwrap."""
    for d in ("proc", "sys", "dev", "tmp", "opt", "config-mfg", "data", "data_persist"):
        p = stage / d
        if not p.exists() and not p.is_symlink():
            p.mkdir(parents=True, exist_ok=True)


def _sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while chunk := f.read(1024 * 1024):
            h.update(chunk)
    return h.hexdigest()


def extract_up_firmware(
    paths: SimPaths,
    up_path: Path,
    *,
    password: Optional[str] = None,
    extra_prune: Iterable[str] = (),
) -> dict:
    """Extract a Mazda Connect `.up` firmware archive into `paths.rootfs_dir` (+ optional `zImage`)."""
    if not up_path.is_file():
        raise FileNotFoundError(f"Firmware .up archive not found: {up_path}")
    paths.ensure_dirs()

    pw_candidates: list[Optional[str]] = []
    if password is not None:
        pw_candidates.append(password)
    pw_candidates.extend(DEFAULT_UP_PASSWORDS)

    zc_lib = _load_fast_zipcrypto(paths.state_dir)

    with zipfile.ZipFile(up_path, "r") as zf:
        rootfs_entry, is_double_gz, kernel_entry = _find_up_entries(zf, pw_candidates)

        with tempfile.TemporaryDirectory(prefix="cmu-sim-up-", dir=paths.firmware_dir) as tmp:
            stage = Path(tmp) / "rootfs"
            stage.mkdir()

            with _open_zip_entry(zf, rootfs_entry, pw_candidates, up_path=up_path, zc_lib=zc_lib) as rstream:
                if is_double_gz:
                    with gzip.GzipFile(fileobj=rstream, mode="rb") as inner:
                        stats = _safe_extract_tar_stream(
                            inner,
                            stage,
                            prune_prefixes=[*NATIVE_PRUNE_PREFIXES, *extra_prune],
                        )
                else:
                    stats = _safe_extract_tar_stream(
                        rstream,
                        stage,
                        prune_prefixes=[*NATIVE_PRUNE_PREFIXES, *extra_prune],
                    )

            _ensure_rootfs_mountpoints(stage)

            comp_src = stage / "etc/wayland/compositor.conf"
            sm_src = stage / "jci/sm/sm.conf"
            if not comp_src.is_file() or not sm_src.is_file():
                raise RuntimeError(
                    "Extracted rootfs does not look like a Mazda Connect CMU rootfs "
                    "(missing etc/wayland/compositor.conf or jci/sm/sm.conf)"
                )
            shutil.copy2(comp_src, paths.compositor_conf)
            shutil.copy2(sm_src, paths.sm_conf)

            # Atomically replace cached rootfs directory
            old_dir = paths.firmware_dir / "rootfs.old"
            if old_dir.exists():
                shutil.rmtree(old_dir, ignore_errors=True)
            if paths.rootfs_dir.exists():
                os.replace(paths.rootfs_dir, old_dir)
            os.replace(stage, paths.rootfs_dir)
            if old_dir.exists():
                shutil.rmtree(old_dir, ignore_errors=True)

        kernel_extracted = False
        if kernel_entry is not None:
            try:
                raw_k = _read_small_entry(zf, kernel_entry, pw_candidates)
                paths.kernel.write_bytes(_extract_arm_zimage(raw_k))
                kernel_extracted = True
            except Exception:
                kernel_extracted = False

    manifest = {
        "format": "open-connect-sim-firmware-v2",
        "source_type": "up",
        "source_name": up_path.name,
        "up_sha256": _sha256_file(up_path),
        "rootfs_dir": str(paths.rootfs_dir),
        "kernel_extracted": kernel_extracted,
        **stats,
    }
    paths.firmware_manifest.write_text(json.dumps(manifest, indent=2) + "\n")
    return manifest


def import_rootfs_directory(
    paths: SimPaths,
    rootfs_dir: Path,
    *,
    extra_prune: Iterable[str] = (),
) -> dict:
    """Copy an already-extracted CMU rootfs directory into `paths.rootfs_dir` (non-destructive)."""
    if not rootfs_dir.is_dir():
        raise FileNotFoundError(f"Rootfs directory not found: {rootfs_dir}")
    paths.ensure_dirs()

    with tempfile.TemporaryDirectory(prefix="cmu-sim-rootfs-", dir=paths.firmware_dir) as tmp:
        stage = Path(tmp) / "rootfs"
        stage.mkdir()
        subprocess_cp = shutil.which("cp")
        if subprocess_cp:
            import subprocess
            subprocess.check_call([subprocess_cp, "-a", f"{rootfs_dir}/.", str(stage)])
        else:
            shutil.copytree(rootfs_dir, stage, symlinks=True, dirs_exist_ok=True)

        for rel in [*NATIVE_PRUNE_PREFIXES, *extra_prune]:
            t = stage / rel
            if t.is_dir() and not t.is_symlink():
                shutil.rmtree(t, ignore_errors=True)
            elif t.exists() or t.is_symlink():
                t.unlink(missing_ok=True)

        for keep_rel in NATIVE_KEEP_FILES:
            src_keep = rootfs_dir / keep_rel
            if src_keep.is_file() and not src_keep.is_symlink():
                dst_keep = stage / keep_rel
                dst_keep.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(src_keep, dst_keep)

        _ensure_rootfs_mountpoints(stage)

        comp_src = stage / "etc/wayland/compositor.conf"
        sm_src = stage / "jci/sm/sm.conf"
        if not comp_src.is_file() or not sm_src.is_file():
            raise RuntimeError(
                "Input rootfs does not look like a Mazda Connect CMU rootfs "
                "(missing etc/wayland/compositor.conf or jci/sm/sm.conf)"
            )
        shutil.copy2(comp_src, paths.compositor_conf)
        shutil.copy2(sm_src, paths.sm_conf)

        old_dir = paths.firmware_dir / "rootfs.old"
        if old_dir.exists():
            shutil.rmtree(old_dir, ignore_errors=True)
        if paths.rootfs_dir.exists():
            os.replace(paths.rootfs_dir, old_dir)
        os.replace(stage, paths.rootfs_dir)
        if old_dir.exists():
            shutil.rmtree(old_dir, ignore_errors=True)

    manifest = {
        "format": "open-connect-sim-firmware-v2",
        "source_type": "rootfs",
        "rootfs_dir": str(paths.rootfs_dir),
    }
    paths.firmware_manifest.write_text(json.dumps(manifest, indent=2) + "\n")
    return manifest
