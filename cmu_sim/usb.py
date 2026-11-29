# SPDX-License-Identifier: AGPL-3.0-or-later
"""Virtual USB flash drive management for native and QEMU simulator sessions.

Mazda Connect mounts physical USB drives at `/tmp/mnt/sda1` and `/tmp/mnt/sdb1`
(with `/mnt -> /tmp/mnt` symlinked in the OEM rootfs, so `/mnt/sda1` and
`/mnt/sdb1` resolve to the same directories).

This module provides a uniform, atomic insert/eject/status API across:
  - Native `bwrap` sessions (directly staging into `guest_tmp/mnt/<slot>`)
  - Full-system QEMU sessions (pushing/removing `/tmp/mnt/<slot>` via `exec.sock`)
"""

from __future__ import annotations

import json
import os
import re
import shlex
import shutil
import tempfile
import time
from dataclasses import asdict, dataclass
from pathlib import Path
from typing import Optional

from .exec_client import ExecAgentClient

DEFAULT_USB_SLOT = "sda1"
VALID_SLOTS = ("sda1", "sdb1")
_SLOT_RE = re.compile(r"^sd[a-z][1-9]$")

# Built-in USB presets available via CLI (--preset), Python API, and viewer dropdown.
BUILTIN_USB_PRESETS: dict[str, dict[str, str]] = {
    "empty": {
        "id": "empty",
        "label": "Empty USB drive",
        "description": "Empty writable USB root directory",
    },
}


def validate_usb_slot(slot: str) -> str:
    s = (slot or DEFAULT_USB_SLOT).strip()
    if not _SLOT_RE.match(s):
        raise ValueError(f"Invalid USB slot {slot!r}: expected e.g. 'sda1' or 'sdb1'")
    return s


def parse_usb_spec(spec: str) -> tuple[str, Optional[str], Optional[str]]:
    """Parse a `--usb` argument into `(slot, source_path, preset)`.

    Accepted forms:
      - `./my-usb` -> `("sda1", "./my-usb", None)`
      - `sdb1=./my-usb` -> `("sdb1", "./my-usb", None)`
      - `empty` or `sda1=empty` -> `("sda1", None, "empty")`
    """
    raw = spec.strip()
    if not raw:
        raise ValueError("USB spec must not be empty")
    slot = DEFAULT_USB_SLOT
    val = raw
    if "=" in raw:
        maybe_slot, rest = raw.split("=", 1)
        if _SLOT_RE.match(maybe_slot.strip()):
            slot = validate_usb_slot(maybe_slot)
            val = rest.strip()
    if val in BUILTIN_USB_PRESETS:
        return slot, None, val
    return slot, val, None


@dataclass
class UsbSlotState:
    slot: str
    guest_path: str
    alt_path: str
    source: Optional[str]
    preset: Optional[str]
    label: str
    file_count: int
    inserted_at: float

    def to_dict(self) -> dict:
        return asdict(self)

    @classmethod
    def from_dict(cls, data: dict) -> "UsbSlotState":
        return cls(
            slot=str(data["slot"]),
            guest_path=str(data["guest_path"]),
            alt_path=str(data["alt_path"]),
            source=data.get("source"),
            preset=data.get("preset"),
            label=str(data.get("label", data["slot"])),
            file_count=int(data.get("file_count", 0)),
            inserted_at=float(data.get("inserted_at", 0.0)),
        )


def _count_files(directory: Path) -> int:
    total = 0
    for _, _, files in os.walk(directory):
        total += len(files)
    return total


def _populate_staging_dir(
    staging: Path,
    source: Optional[str | Path],
    preset: Optional[str],
) -> tuple[Optional[str], Optional[str], str, int]:
    """Populate `staging` directory from a host path or preset.

    Returns `(source_str, preset_str, label, file_count)`.
    """
    staging.mkdir(parents=True, exist_ok=True)
    if source is not None:
        src_p = Path(source).expanduser().resolve()
        if not src_p.exists():
            raise FileNotFoundError(f"USB source path not found: {src_p}")
        if src_p.is_dir():
            shutil.copytree(src_p, staging, symlinks=True, dirs_exist_ok=True)
            label = src_p.name or "usb"
        elif src_p.is_file():
            shutil.copy2(src_p, staging / src_p.name)
            label = src_p.name
        else:
            raise ValueError(f"Unsupported USB source type: {src_p}")
        return str(src_p), None, label, _count_files(staging)

    preset_id = preset or "empty"
    if preset_id not in BUILTIN_USB_PRESETS:
        raise ValueError(
            f"Unknown USB preset {preset_id!r}. Available: {', '.join(sorted(BUILTIN_USB_PRESETS))}"
        )
    return None, preset_id, BUILTIN_USB_PRESETS[preset_id]["label"], 0


def discover_usb_presets(usb_dir: Optional[Path] = None) -> list[dict]:
    """Return UI-ready dropdown options (built-in presets + optional `--usb-dir` entries)."""
    items: list[dict] = [
        {
            "id": f"preset:{pid}",
            "label": meta["label"],
            "description": meta["description"],
            "preset": pid,
            "source": None,
        }
        for pid, meta in BUILTIN_USB_PRESETS.items()
    ]
    if usb_dir is not None:
        base = Path(usb_dir).expanduser().resolve()
        if base.is_dir():
            for child in sorted(base.iterdir(), key=lambda p: p.name.lower()):
                if child.name.startswith("."):
                    continue
                if child.is_dir() or child.is_file():
                    kind = "folder" if child.is_dir() else "file"
                    items.append(
                        {
                            "id": f"path:{child}",
                            "label": f"{child.name} ({kind})",
                            "description": str(child),
                            "preset": None,
                            "source": str(child),
                        }
                    )
    return items


class UsbManager:
    """Manages virtual USB flash drives for a single simulator session."""

    def __init__(
        self,
        run_dir: Path,
        *,
        backend: str,
        guest_tmp: Optional[Path] = None,
        exec_sock: Optional[Path] = None,
        usb_dir: Optional[Path] = None,
        on_change=None,
    ) -> None:
        if backend not in ("native", "qemu"):
            raise ValueError(f"Unsupported USB backend: {backend!r}")
        self.run_dir = Path(run_dir)
        self.backend = backend
        self.guest_tmp = Path(guest_tmp) if guest_tmp else (self.run_dir / "guest_tmp")
        self.exec_sock = Path(exec_sock) if exec_sock else (self.run_dir / "control" / "exec.sock")
        self.usb_dir = Path(usb_dir).expanduser().resolve() if usb_dir else None
        self.state_file = self.run_dir / "usb_state.json"
        self._on_change = on_change

    @classmethod
    def from_session_meta(cls, run_dir: Path, meta: dict) -> "UsbManager":
        backend = str(meta.get("backend") or "qemu")
        guest_tmp = Path(meta["guest_tmp"]) if meta.get("guest_tmp") else (run_dir / "guest_tmp")
        ctrl_dir = Path(meta["control_dir"]) if meta.get("control_dir") else (run_dir / "control")
        usb_dir = Path(meta["usb_dir"]) if meta.get("usb_dir") else None
        return cls(
            run_dir,
            backend=backend,
            guest_tmp=guest_tmp,
            exec_sock=ctrl_dir / "exec.sock",
            usb_dir=usb_dir,
        )

    def _load_state(self) -> dict[str, UsbSlotState]:
        if not self.state_file.is_file():
            return {}
        try:
            raw = json.loads(self.state_file.read_text())
            slots = raw.get("slots", {}) if isinstance(raw, dict) else {}
            return {k: UsbSlotState.from_dict(v) for k, v in slots.items() if isinstance(v, dict)}
        except Exception:
            return {}

    def _save_state(self, slots: dict[str, UsbSlotState]) -> None:
        self.run_dir.mkdir(parents=True, exist_ok=True)
        payload = {
            "backend": self.backend,
            "slots": {k: v.to_dict() for k, v in sorted(slots.items())},
        }
        tmp = self.state_file.with_suffix(".json.tmp")
        tmp.write_text(json.dumps(payload, indent=2) + "\n")
        os.replace(tmp, self.state_file)

    def host_slot_path(self, slot: str = DEFAULT_USB_SLOT) -> Path:
        """Return host path backing `/tmp/mnt/<slot>` (native backend only)."""
        s = validate_usb_slot(slot)
        if self.backend != "native":
            raise RuntimeError("host_slot_path() is only available for the native backend")
        return self.guest_tmp / "mnt" / s

    def presets(self) -> list[dict]:
        return discover_usb_presets(self.usb_dir)

    def status(self) -> dict[str, UsbSlotState]:
        slots = self._load_state()
        if self.backend == "native":
            mnt_dir = self.guest_tmp / "mnt"
            live: dict[str, UsbSlotState] = {}
            for slot, st in slots.items():
                if (mnt_dir / slot).is_dir():
                    live[slot] = st
            if live != slots:
                self._save_state(live)
            return live
        return slots

    def insert(
        self,
        source: Optional[str | Path] = None,
        *,
        slot: str = DEFAULT_USB_SLOT,
        preset: Optional[str] = None,
        label: Optional[str] = None,
    ) -> UsbSlotState:
        s = validate_usb_slot(slot)
        guest_path = f"/tmp/mnt/{s}"
        alt_path = f"/mnt/{s}"

        if self.backend == "native":
            mnt_dir = self.guest_tmp / "mnt"
            mnt_dir.mkdir(parents=True, exist_ok=True)
            stage = mnt_dir / f".usb-stage-{s}-{os.getpid()}-{time.monotonic_ns()}"
            old = mnt_dir / f".usb-old-{s}-{os.getpid()}-{time.monotonic_ns()}"
            target = mnt_dir / s
            try:
                src_str, preset_str, auto_label, nfiles = _populate_staging_dir(stage, source, preset)
                if target.exists():
                    os.replace(target, old)
                os.replace(stage, target)
            except Exception:
                shutil.rmtree(stage, ignore_errors=True)
                raise
            finally:
                if old.exists():
                    shutil.rmtree(old, ignore_errors=True)
        else:
            with tempfile.TemporaryDirectory(prefix="cmu-usb-") as td:
                stage = Path(td) / "usb"
                src_str, preset_str, auto_label, nfiles = _populate_staging_dir(stage, source, preset)
                client = ExecAgentClient(str(self.exec_sock))
                guest_stage = f"/tmp/mnt/.usb-stage-{s}"
                res = client.exec(
                    f"rm -rf {shlex.quote(guest_stage)} && mkdir -p {shlex.quote(guest_stage)}"
                )
                if res.returncode != 0:
                    raise RuntimeError(f"Guest USB staging failed (rc={res.returncode}): {res.output}")
                if nfiles > 0:
                    client.push_dir(stage, guest_stage)
                swap = client.exec(
                    f"rm -rf {shlex.quote(guest_path)} && mv {shlex.quote(guest_stage)} {shlex.quote(guest_path)}"
                )
                if swap.returncode != 0:
                    raise RuntimeError(f"Guest USB mount failed (rc={swap.returncode}): {swap.output}")

        st = UsbSlotState(
            slot=s,
            guest_path=guest_path,
            alt_path=alt_path,
            source=src_str,
            preset=preset_str,
            label=label or auto_label,
            file_count=nfiles,
            inserted_at=time.time(),
        )
        slots = self._load_state()
        slots[s] = st
        self._save_state(slots)
        if self._on_change is not None:
            try:
                self._on_change("insert", s, slots)
            except Exception:
                pass
        return st

    def eject(self, slot: str = DEFAULT_USB_SLOT) -> bool:
        s = validate_usb_slot(slot)
        guest_path = f"/tmp/mnt/{s}"
        slots = self._load_state()
        was_present = s in slots

        if self.backend == "native":
            target = self.guest_tmp / "mnt" / s
            if target.exists():
                was_present = True
                shutil.rmtree(target, ignore_errors=True)
        else:
            client = ExecAgentClient(str(self.exec_sock))
            res = client.exec(f"if [ -e {shlex.quote(guest_path)} ]; then rm -rf {shlex.quote(guest_path)}; echo EJECTED; fi")
            if res.returncode != 0:
                raise RuntimeError(f"Guest USB eject failed (rc={res.returncode}): {res.output}")
            if "EJECTED" in res.output:
                was_present = True

        if s in slots:
            del slots[s]
            self._save_state(slots)
        if self._on_change is not None:
            try:
                self._on_change("eject", s, slots)
            except Exception:
                pass
        return was_present

    def eject_all(self) -> list[str]:
        ejected: list[str] = []
        for s in list(self.status().keys()):
            if self.eject(s):
                ejected.append(s)
        return ejected
