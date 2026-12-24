"""Lab configuration, safety guards, run logging and VM lifecycle logic."""

from __future__ import annotations

import json
import ntpath
import os
import plistlib
import re
import secrets
import shutil
import subprocess
import time
from dataclasses import dataclass, field
from datetime import datetime, timezone
from pathlib import Path
from typing import Any

import yaml

from .utm import CmdResult, Utm, UtmError

AGENT_MARKER = "AGENT_OK"


class LabError(RuntimeError):
    """Operational failure with a human-readable message."""


class GuardError(LabError):
    """A destructive or mutating operation was refused by the safety layer."""


# ---------------------------------------------------------------------------
# Time / labels / run directories
# ---------------------------------------------------------------------------

def utc_now() -> datetime:
    return datetime.now(timezone.utc)


def utc_stamp(now: datetime | None = None) -> str:
    return (now or utc_now()).strftime("%Y%m%dT%H%M%SZ")


def utc_iso(now: datetime | None = None) -> str:
    return (now or utc_now()).strftime("%Y-%m-%dT%H:%M:%SZ")


_LABEL_RE = re.compile(r"[^A-Za-z0-9_.-]+")


def safe_label(label: str, default: str = "run") -> str:
    cleaned = _LABEL_RE.sub("-", (label or "").strip()).strip("-._")
    return cleaned[:60] or default


def new_run_dir(runs_dir: Path, label: str, now: datetime | None = None) -> Path:
    runs_dir.mkdir(parents=True, exist_ok=True)
    base = f"{utc_stamp(now)}-{safe_label(label)}"
    candidate = runs_dir / base
    n = 1
    while candidate.exists():
        n += 1
        candidate = runs_dir / f"{base}-{n}"
    candidate.mkdir(parents=True)
    return candidate


def write_run(
    run_dir: Path,
    *,
    kind: str,
    vm: str,
    result: CmdResult,
    guest_command: list[str] | None = None,
    label: str | None = None,
    extra: dict[str, Any] | None = None,
) -> dict[str, Any]:
    """Persist a command result under ``run_dir`` (stdout/stderr/meta.json)."""
    out, err = result.text()
    (run_dir / "stdout.txt").write_text(out, encoding="utf-8", errors="replace")
    (run_dir / "stderr.txt").write_text(err, encoding="utf-8", errors="replace")
    meta: dict[str, Any] = {
        "schema": 1,
        "kind": kind,
        "label": label or run_dir.name,
        "vm": vm,
        "argv": result.argv,
        "guest_command": guest_command,
        "recorded_utc": utc_iso(),
        "duration_s": round(result.duration_s, 3),
        "exit_code": result.returncode,
        "timed_out": result.timed_out,
        "stdout_bytes": len(out.encode("utf-8", "replace")),
        "stderr_bytes": len(err.encode("utf-8", "replace")),
    }
    if extra:
        meta.update(extra)
    (run_dir / "meta.json").write_text(json.dumps(meta, indent=2) + "\n", encoding="utf-8")
    return meta


# ---------------------------------------------------------------------------
# Disk helpers
# ---------------------------------------------------------------------------

def free_gib(path: Path) -> float:
    return round(shutil.disk_usage(str(path)).free / (1024 ** 3), 2)


def du_bytes(path: Path) -> int:
    if not path.exists():
        return 0
    r = subprocess.run(["du", "-sk", str(path)], capture_output=True, text=True)
    if r.returncode != 0 or not r.stdout.strip():
        return 0
    try:
        return int(r.stdout.split()[0]) * 1024
    except ValueError:
        return 0


def human_bytes(n: int | float) -> str:
    value = float(n)
    for unit in ("B", "KiB", "MiB", "GiB", "TiB"):
        if abs(value) < 1024 or unit == "TiB":
            return f"{value:.1f} {unit}" if unit != "B" else f"{int(value)} B"
        value /= 1024
    return f"{value:.1f} TiB"


# ---------------------------------------------------------------------------
# Configuration
# ---------------------------------------------------------------------------

def default_repo_root() -> Path:
    env = os.environ.get("HWID_LAB_ROOT")
    if env:
        return Path(env).expanduser().resolve()
    # src/hwid_lab/lab.py -> repo root
    return Path(__file__).resolve().parents[2]


@dataclass
class LabConfig:
    repo_root: Path
    utmctl: Path
    source_vm: str
    base_vm: str
    work_vm: str
    min_free_gib: float
    start_timeout_s: float
    exec_timeout_s: float
    guest_root: str
    disable_secure_boot: bool
    enable_test_signing: bool
    reboot_timeout_s: float
    prune_keep: int
    keyless_vars_template: str = "edk2-arm-vars.fd"
    documents_dir: Path | None = None
    runs_dir: Path = field(default_factory=Path)

    def __post_init__(self) -> None:
        validate_config(self)

    @property
    def lab_dir(self) -> Path:
        return self.repo_root / "lab"

    @property
    def health_script(self) -> Path:
        return self.lab_dir / "Health.ps1"

    @property
    def baseline_script(self) -> Path:
        return self.lab_dir / "capture-baseline.ps1"

    @property
    def keyless_vars_path(self) -> Path:
        """UTM's keyless UEFI variable-store template for ARM64 guests."""
        return self.utmctl.resolve().parent.parent / "Resources/qemu" / self.keyless_vars_template

    def guest_path(self, *parts: str) -> str:
        root = self.guest_root.rstrip("\\/")
        return "\\".join([root, *[p.strip("\\/") for p in parts]])


def validate_config(cfg: LabConfig) -> None:
    names = [cfg.source_vm, cfg.base_vm, cfg.work_vm]
    if any(not isinstance(n, str) or not n.strip() for n in names):
        raise LabError("source_vm, base_vm and work_vm must all be non-empty names")
    if len(set(names)) != 3:
        raise LabError(f"source_vm, base_vm and work_vm must be distinct (got {names})")
    if any(n != n.strip() for n in names):
        raise LabError("VM names must not have leading/trailing whitespace")
    if cfg.min_free_gib < 0 or cfg.start_timeout_s <= 0 or cfg.exec_timeout_s <= 0:
        raise LabError("min_free_gib must be >= 0 and timeouts must be > 0")
    if not cfg.guest_root or not cfg.guest_root.strip():
        raise LabError("guest_root must be set")


def load_config(repo_root: Path | None = None, config_path: Path | None = None) -> LabConfig:
    root = (repo_root or default_repo_root()).expanduser().resolve()
    path = config_path or (root / "config/lab.yaml")
    if not path.exists():
        raise LabError(f"config not found: {path}")
    raw = yaml.safe_load(path.read_text(encoding="utf-8")) or {}
    work = raw.get("work") or {}
    try:
        cfg = LabConfig(
            repo_root=root,
            utmctl=Path(os.path.expanduser(str(raw["utmctl"]))),
            source_vm=str(raw["source_vm"]),
            base_vm=str(raw["base_vm"]),
            work_vm=str(raw["work_vm"]),
            min_free_gib=float(raw.get("min_free_gib", 8)),
            start_timeout_s=float(raw.get("start_timeout_s", 300)),
            exec_timeout_s=float(raw.get("exec_timeout_s", 120)),
            guest_root=str(raw.get("guest_root", r"C:\ProgramData\hwidlab")),
            disable_secure_boot=bool(work.get("disable_secure_boot", True)),
            enable_test_signing=bool(work.get("enable_test_signing", True)),
            reboot_timeout_s=float(work.get("reboot_timeout_s", 300)),
            prune_keep=int(raw.get("prune_keep", 20)),
            keyless_vars_template=str(work.get("keyless_vars_template", "edk2-arm-vars.fd")),
            documents_dir=Path(os.path.expanduser(raw["documents_dir"])) if raw.get("documents_dir") else None,
            runs_dir=root / "runs",
        )
    except KeyError as exc:
        raise LabError(f"missing required config key: {exc}") from exc
    except (TypeError, ValueError) as exc:
        raise LabError(f"invalid config value: {exc}") from exc
    return cfg


# ---------------------------------------------------------------------------
# Safety guards: the source VM can never be mutated, the base VM is protected,
# only the work VM may be freely destroyed/recreated.
# ---------------------------------------------------------------------------

MUTABLE_KEYS = {"base": "base_vm", "work": "work_vm"}


def resolve_mutable_vm(cfg: LabConfig, key: str) -> str:
    if key not in MUTABLE_KEYS:
        raise GuardError(f"refusing to mutate '{key}': only {sorted(MUTABLE_KEYS)} may be changed")
    name = getattr(cfg, MUTABLE_KEYS[key])
    if name == cfg.source_vm:
        raise GuardError(f"refusing to mutate '{name}': it is the read-only source VM")
    return name


def resolve_any_vm(cfg: LabConfig, key: str) -> str:
    if key == "source":
        return cfg.source_vm
    return resolve_mutable_vm(cfg, key)


def guard_delete_work(cfg: LabConfig, name: str) -> None:
    """Only the work VM is deletable through the normal reset path."""
    if name == cfg.source_vm:
        raise GuardError("refusing to delete the source VM")
    if name != cfg.work_vm:
        raise GuardError(f"refusing to delete '{name}': only the work VM ({cfg.work_vm}) may be deleted here")


def guard_delete_base(cfg: LabConfig, name: str) -> None:
    """The base VM only via an explicit clone-base --force."""
    if name == cfg.source_vm:
        raise GuardError("refusing to delete the source VM")
    if name != cfg.base_vm:
        raise GuardError(f"refusing to delete '{name}': not the base VM ({cfg.base_vm})")
    if name == cfg.work_vm:
        raise GuardError("refusing to delete the work VM through the base path")


def guard_clone_target(cfg: LabConfig, name: str) -> None:
    if name == cfg.source_vm:
        raise GuardError("refusing to clone over the source VM")
    if name != cfg.base_vm:
        raise GuardError(f"refusing to clone to '{name}': base clones must be named '{cfg.base_vm}'")


# ---------------------------------------------------------------------------
# UTM bundle config patching
# ---------------------------------------------------------------------------

def fresh_mac(exclude: set[str] | None = None) -> str:
    """Generate a unique locally administered QEMU MAC address."""
    excluded = {m.lower() for m in (exclude or set())}
    while True:
        mac = "52:54:00:" + ":".join(f"{b:02X}" for b in secrets.token_bytes(3))
        if mac.lower() not in excluded:
            return mac


def patch_work_config(
    bundle_dir: Path,
    *,
    disable_secure_boot: bool = True,
    keyless_vars_template: Path | None = None,
    mac: str | None = None,
) -> dict[str, Any]:
    """Harden a fresh work clone and (optionally) put UEFI into Setup Mode.

    UTM's QEMU backend boots its ``-secure`` EDK2 firmware whenever
    ``QEMU.TPMDevice`` is true; there is no separate Secure Boot key, and UTM
    caches VM configs in memory so editing TPMDevice on disk is unreliable
    while the app is running. Secure Boot is only *enforced* once keys are
    enrolled, so instead of touching the config or removing the vTPM we
    overwrite the clone's ``Data/efi_vars.fd`` with UTM's keyless
    ``edk2-arm-vars.fd`` template. The firmware boots in Setup Mode
    (``Confirm-SecureBootUEFI`` -> False), the vTPM stays attached, and
    Windows accepts ``bcdedit /set testsigning on``. The base clone is never
    touched.
    """
    cfg_path = bundle_dir / "config.plist"
    if not cfg_path.exists():
        raise LabError(f"config.plist not found in {bundle_dir}")
    raw = cfg_path.read_bytes()
    fmt = plistlib.FMT_BINARY if raw.startswith(b"bplist") else plistlib.FMT_XML
    data = plistlib.loads(raw)
    changes: dict[str, Any] = {}

    if disable_secure_boot:
        template = Path(keyless_vars_template) if keyless_vars_template else None
        if template is None or not template.is_file():
            raise LabError(f"keyless UEFI variable-store template not found: {template}")
        vars_path = bundle_dir / "Data/efi_vars.fd"
        vars_path.parent.mkdir(parents=True, exist_ok=True)
        vars_path.write_bytes(template.read_bytes())
        changes["efi_vars.fd"] = f"keyless-template:{template.name}"
        changes["secure_boot"] = "setup-mode"

    # Each clone gets its own NIC MAC: UTM's clone keeps the source's MAC,
    # which would put two VMs on the vmnet-shared segment with the same address.
    if mac is not None:
        networks = data.get("Network") or []
        if networks:
            networks[0]["MacAddress"] = mac
            data["Network"] = networks
            changes["MacAddress"] = mac
        else:
            changes["MacAddress"] = "no-network-adapter"

    # Defensive isolation: no shared folders, no clipboard, no USB passthrough.
    sharing = data.setdefault("Sharing", {})
    if sharing.get("DirectoryShareMode") != "None":
        sharing["DirectoryShareMode"] = "None"
        changes["DirectoryShareMode"] = "None"
    sharing["ClipboardSharing"] = False
    sharing["DirectoryShareReadOnly"] = False
    inp = data.setdefault("Input", {})
    if inp.get("UsbSharing"):
        changes["UsbSharing"] = False
    inp["UsbSharing"] = False

    tmp = cfg_path.with_name("config.plist.tmp")
    tmp.write_bytes(plistlib.dumps(data, fmt=fmt, sort_keys=False))
    os.replace(tmp, cfg_path)
    return changes


def read_work_config(bundle_dir: Path) -> dict[str, Any]:
    raw = (bundle_dir / "config.plist").read_bytes()
    return plistlib.loads(raw)


# ---------------------------------------------------------------------------
# Reset step recorder
# ---------------------------------------------------------------------------

class Recorder:
    def __init__(self) -> None:
        self.steps: list[dict[str, Any]] = []
        self.started = time.monotonic()

    def add(self, step: str, result: CmdResult | None = None, **extra: Any) -> None:
        entry: dict[str, Any] = {"step": step}
        if result is not None:
            out, err = result.text()
            entry.update(
                argv=result.argv,
                exit_code=result.returncode,
                timed_out=result.timed_out,
                duration_s=round(result.duration_s, 3),
                stdout=out[-4000:],
                stderr=err[-4000:],
            )
        if extra:
            entry.update(extra)
        entry["elapsed_s"] = round(time.monotonic() - self.started, 2)
        self.steps.append(entry)

    def info(self, step: str, **extra: Any) -> None:
        self.add(step, None, **extra)

    def as_dict(self) -> dict[str, Any]:
        return {"steps": self.steps, "elapsed_s": round(time.monotonic() - self.started, 2)}


# ---------------------------------------------------------------------------
# Lab
# ---------------------------------------------------------------------------

class Lab:
    def __init__(self, cfg: LabConfig):
        self.cfg = cfg
        self.utm = Utm(cfg.utmctl, cfg.documents_dir)

    # -- small helpers ----------------------------------------------------
    def ensure_disk(self, headroom_factor: float = 1.0) -> float:
        free = free_gib(self.cfg.repo_root)
        need = self.cfg.min_free_gib * headroom_factor
        if free < need:
            raise LabError(
                f"only {free:.1f} GiB free at {self.cfg.repo_root}; need at least {need:.1f} GiB. "
                "Run `vmctl prune --yes` or free disk space first."
            )
        return free

    def existing_macs(self, exclude_name: str | None = None) -> set[str]:
        """MAC addresses configured for all VMs except ``exclude_name``."""
        macs: set[str] = set()
        for info in self.utm.list_vms():
            if info.name == exclude_name:
                continue
            bundle = self.utm.bundle_path(info.name)
            if not bundle:
                continue
            try:
                data = read_work_config(bundle)
            except Exception:
                continue
            for net in data.get("Network") or []:
                value = net.get("MacAddress")
                if isinstance(value, str) and value:
                    macs.add(value)
        return macs

    def vm_state(self, name: str) -> dict[str, Any]:
        info = self.utm.find(name)
        bundle = self.utm.bundle_path(name)
        state: dict[str, Any] = {
            "name": name,
            "exists": info is not None,
            "status": info.status if info else None,
            "uuid": info.uuid if info else None,
            "bundle": str(bundle) if bundle else None,
            "bundle_bytes": du_bytes(bundle) if bundle else 0,
            "ip": self.utm.ip_addresses(name) if info and info.status == "started" else [],
        }
        return state

    # -- guest probes -----------------------------------------------------
    def guest_exec_raw(self, name: str, argv: list[str], timeout: float | None = None) -> CmdResult:
        return self.utm.exec(name, argv, timeout=timeout or self.cfg.exec_timeout_s)

    def wait_agent(self, name: str, timeout: float, poll_s: float = 2.0) -> float:
        """Wait until the guest answers via QEMU guest agent; returns seconds waited."""
        started = time.monotonic()
        deadline = started + timeout
        last = "no attempt yet"
        while time.monotonic() < deadline:
            status = self.utm.status(name)
            if status == "started":
                r = self.utm.exec(name, ["cmd.exe", "/c", "echo", AGENT_MARKER], timeout=15)
                out, err = r.text()
                if r.ok and AGENT_MARKER in out:
                    return round(time.monotonic() - started, 1)
                last = (err.strip() or out.strip() or f"exit {r.returncode}")[:240]
            else:
                last = f"vm status: {status}"
            time.sleep(poll_s)
        raise LabError(f"guest agent on '{name}' not ready within {timeout:.0f}s (last: {last})")

    def boot_time(self, name: str, timeout: float = 20) -> str | None:
        script = "(Get-CimInstance Win32_OperatingSystem).LastBootUpTime.ToUniversalTime().ToString('o')"
        r = self.utm.exec(name, ["powershell.exe", "-NoProfile", "-Command", script], timeout=timeout)
        out, _ = r.text()
        out = out.strip()
        if r.ok and out:
            return out.splitlines()[-1].strip()
        return None

    def reboot_and_wait(self, name: str, timeout: float) -> str:
        """Reboot the guest and wait until it comes back with a new boot time."""
        before = self.boot_time(name)
        # The exec call may be cut off by the reboot; that is expected.
        self.utm.exec(name, ["cmd.exe", "/c", "shutdown", "/r", "/t", "0", "/f"], timeout=20)
        started = time.monotonic()
        deadline = started + timeout
        time.sleep(4)
        while time.monotonic() < deadline:
            if self.utm.status(name) != "started":
                time.sleep(3)
                continue
            after = self.boot_time(name)
            if after and (before is None or after != before):
                # Agent answers and the OS boot time changed: reboot completed.
                self.wait_agent(name, timeout=max(30.0, deadline - time.monotonic()))
                return after
            time.sleep(3)
        raise LabError(f"guest '{name}' did not finish rebooting within {timeout:.0f}s")

    # -- logging wrapper for guest commands ------------------------------
    def _run_logged(
        self,
        *,
        kind: str,
        label: str,
        vm_name: str,
        result: CmdResult,
        guest_command: list[str] | None = None,
        extra: dict[str, Any] | None = None,
    ) -> Path:
        run_dir = new_run_dir(self.cfg.runs_dir, label)
        write_run(run_dir, kind=kind, vm=vm_name, result=result, guest_command=guest_command, label=label, extra=extra)
        return run_dir

    def _ensure_guest_dir(self, name: str, guest_dir: str) -> None:
        """Create a guest directory (utmctl file push does not create parents)."""
        if not guest_dir:
            return
        script = (
            "$p = '" + guest_dir.replace("'", "''") + "'; "
            "if (-not (Test-Path -LiteralPath $p)) { New-Item -ItemType Directory -Force -Path $p | Out-Null }"
        )
        r = self.utm.exec(name, ["powershell.exe", "-NoProfile", "-Command", script], timeout=60)
        if not r.ok:
            out, err = r.text()
            raise LabError(f"failed to create guest directory {guest_dir}: {(err or out).strip()}")

    def exec_logged(
        self,
        key: str,
        argv: list[str],
        *,
        timeout: float | None = None,
        label: str | None = None,
    ) -> tuple[Path, CmdResult, str]:
        name = resolve_mutable_vm(self.cfg, key)
        t = timeout or self.cfg.exec_timeout_s
        label = label or f"exec-{Path(argv[0]).stem or 'cmd'}"
        result = self.utm.exec(name, argv, timeout=t)
        run_dir = self._run_logged(
            kind="exec", label=label, vm_name=name, result=result, guest_command=argv, extra={"timeout_s": t}
        )
        return run_dir, result, name

    def push_file(self, key: str, local_path: Path, guest_path: str, *, label: str | None = None) -> tuple[Path, CmdResult, str]:
        name = resolve_mutable_vm(self.cfg, key)
        data = Path(local_path).read_bytes()
        parent = ntpath.dirname(guest_path)
        if parent and not parent.endswith(":"):
            self._ensure_guest_dir(name, parent)
        result = self.utm.push_bytes(name, guest_path, data, timeout=self.cfg.exec_timeout_s)
        run_dir = self._run_logged(
            kind="push",
            label=label or f"push-{Path(local_path).name}",
            vm_name=name,
            result=result,
            extra={"local_path": str(local_path), "guest_path": guest_path, "bytes": len(data)},
        )
        return run_dir, result, name

    def pull_file(self, key: str, guest_path: str, local_path: Path, *, label: str | None = None) -> tuple[Path, CmdResult, str]:
        name = resolve_mutable_vm(self.cfg, key)
        result = self.utm.pull_bytes(name, guest_path, timeout=self.cfg.exec_timeout_s)
        if result.ok and isinstance(result.stdout, bytes):
            target = Path(local_path)
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(result.stdout)
        run_dir = self._run_logged(
            kind="pull",
            label=label or f"pull-{Path(guest_path).name}",
            vm_name=name,
            result=result,
            extra={"guest_path": guest_path, "local_path": str(local_path), "bytes": len(result.stdout)},
        )
        return run_dir, result, name

    def run_ps_script(
        self,
        key: str,
        script: Path,
        *,
        extra_args: list[str] | None = None,
        timeout: float | None = None,
        label: str | None = None,
    ) -> tuple[Path, CmdResult, str, str]:
        """Push a local .ps1 to the guest and run it with PowerShell."""
        name = resolve_mutable_vm(self.cfg, key)
        script = Path(script)
        if not script.exists():
            raise LabError(f"PowerShell script not found: {script}")
        remote = self.cfg.guest_path(script.name)
        self._ensure_guest_dir(name, self.cfg.guest_root)
        push = self.utm.push_bytes(name, remote, script.read_bytes(), timeout=60)
        if not push.ok:
            out, err = push.text()
            raise LabError(f"failed to push {script.name}: {(err or out).strip()}")
        argv = ["powershell.exe", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", remote, *(extra_args or [])]
        t = timeout or self.cfg.exec_timeout_s
        result = self.utm.exec(name, argv, timeout=t)
        run_dir = self._run_logged(
            kind="run-ps",
            label=label or f"ps-{script.stem}",
            vm_name=name,
            result=result,
            guest_command=argv,
            extra={"script": str(script), "guest_path": remote, "timeout_s": t},
        )
        return run_dir, result, name, remote

    # -- lifecycle --------------------------------------------------------
    def clone_base(self, force: bool = False, stop_source_briefly: bool = False) -> dict[str, Any]:
        """Clone source -> base. ``stop_source_briefly`` is the only path that
        stops/starts the source VM: UTM requires the source stopped to clone.
        The source is always restarted afterwards if it was running."""
        cfg = self.cfg
        guard_clone_target(cfg, cfg.base_vm)
        existing = self.utm.find(cfg.base_vm)
        if existing:
            if not force:
                raise LabError(
                    f"base VM '{cfg.base_vm}' already exists (status: {existing.status}); "
                    "pass --force to delete and recreate it"
                )
            guard_delete_base(cfg, cfg.base_vm)
            if existing.status == "started":
                self._stop_and_confirm(cfg.base_vm, "kill")
            r = self.utm.delete(cfg.base_vm)
            if not r.ok:
                out, err = r.text()
                raise LabError(f"failed to delete old base VM: {(err or out).strip()}")
        source = self.utm.find(cfg.source_vm)
        if not source:
            raise LabError(f"source VM '{cfg.source_vm}' not found in UTM")

        resume_source = False
        if source.status == "started":
            if not stop_source_briefly:
                raise LabError(
                    f"source VM '{cfg.source_vm}' is running and utmctl requires it stopped to clone. "
                    "Re-run with --stop-source-briefly to stop it, clone, and restart it automatically."
                )
            resume_source = True
            self.utm.stop(cfg.source_vm, mode="request")
            deadline = time.monotonic() + 30
            while time.monotonic() < deadline and self.utm.status(cfg.source_vm) == "started":
                time.sleep(1.5)
            if self.utm.status(cfg.source_vm) == "started":
                self._stop_and_confirm(cfg.source_vm, "kill")
        try:
            free_before = self.ensure_disk()
            r = self.utm.clone(cfg.source_vm, cfg.base_vm, timeout=900)
            if not r.ok:
                out, err = r.text()
                raise LabError(f"utmctl clone failed (rc={r.returncode}): {(err or out).strip()}")
            if not self.utm.find(cfg.base_vm):
                raise LabError(f"clone reported success but '{cfg.base_vm}' is not listed by utmctl")
            bundle = self.utm.bundle_path(cfg.base_vm)
            if not bundle:
                raise LabError("cloned base bundle not found at expected UTM documents path")
            mac = fresh_mac(self.existing_macs(exclude_name=cfg.base_vm))
            changes = patch_work_config(bundle, disable_secure_boot=False, mac=mac)
            return {
                "source": source.name,
                "source_status": source.status,
                "source_restarted": resume_source,
                "base": cfg.base_vm,
                "mac": mac,
                "config_changes": changes,
                "free_before_gib": free_before,
                "free_after_gib": free_gib(cfg.repo_root),
                "bundle_bytes": du_bytes(bundle),
            }
        finally:
            if resume_source:
                r = self.utm.start(cfg.source_vm, timeout=120)
                if not r.ok:
                    out, err = r.text()
                    raise LabError(
                        f"clone finished but the source VM '{cfg.source_vm}' could not be restarted: "
                        f"{(err or out).strip()} — start it manually from UTM"
                    )
                try:
                    self.wait_agent(cfg.source_vm, cfg.start_timeout_s)
                except LabError:
                    # The VM is running again; agent readiness is best-effort here.
                    pass

    def _stop_and_confirm(self, name: str, mode: str = "kill", timeout: float = 30.0) -> CmdResult:
        r = self.utm.stop(name, mode=mode)
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if self.utm.status(name) != "started":
                return r
            time.sleep(1.0)
        if mode != "kill":
            r = self.utm.stop(name, mode="kill")
            deadline = time.monotonic() + 15
            while time.monotonic() < deadline:
                if self.utm.status(name) != "started":
                    return r
                time.sleep(1.0)
        raise LabError(f"VM '{name}' is still started after stop --kill")

    def start_vm(self, key: str, *, wait: bool = True, timeout: float | None = None) -> dict[str, Any]:
        name = resolve_mutable_vm(self.cfg, key)
        info = self.utm.find(name)
        if not info:
            raise LabError(f"VM '{name}' does not exist; run `vmctl reset` first")
        if info.status == "started":
            waited = None
            if wait:
                waited = self.wait_agent(name, timeout or self.cfg.start_timeout_s)
            return {"vm": name, "status": "started", "already_running": True, "agent_wait_s": waited}
        r = self.utm.start(name, timeout=120)
        if not r.ok:
            out, err = r.text()
            raise LabError(f"failed to start '{name}': {(err or out).strip()}")
        waited = None
        if wait:
            waited = self.wait_agent(name, timeout or self.cfg.start_timeout_s)
        return {"vm": name, "status": "started", "already_running": False, "agent_wait_s": waited}

    def stop_vm(self, key: str, mode: str = "force") -> dict[str, Any]:
        name = resolve_mutable_vm(self.cfg, key)
        info = self.utm.find(name)
        if not info:
            raise LabError(f"VM '{name}' does not exist")
        if info.status != "started":
            return {"vm": name, "status": info.status, "already_stopped": True}
        if mode == "request":
            self.utm.stop(name, mode="request")
            deadline = time.monotonic() + 30
            while time.monotonic() < deadline:
                if self.utm.status(name) != "started":
                    return {"vm": name, "status": self.utm.status(name) or "stopped", "mode": "request"}
                time.sleep(1.5)
            self._stop_and_confirm(name, "kill")
            return {"vm": name, "status": "stopped", "mode": "request+kill-escalation"}
        self._stop_and_confirm(name, mode)
        return {"vm": name, "status": "stopped", "mode": mode}

    def reset_work(
        self,
        *,
        keep_secure_boot: bool = False,
        test_signing: bool | None = None,
        start: bool = True,
        timeout: float | None = None,
    ) -> dict[str, Any]:
        """Destroy the work VM, re-clone it from the pristine base, prepare it.

        Default profile ("driver"): keyless UEFI variable store -> Setup Mode
        (Secure Boot off, vTPM still attached) + testsigning enabled.
        ``keep_secure_boot=True`` keeps the base variable store instead
        (Microsoft keys enrolled, Secure Boot on, test signing skipped).
        """
        cfg = self.cfg
        guard_delete_work(cfg, cfg.work_vm)
        label = "reset-work" + ("-secureboot" if keep_secure_boot else "")
        run_dir = new_run_dir(cfg.runs_dir, label)
        rec = Recorder()
        summary: dict[str, Any] = {
            "work_vm": cfg.work_vm,
            "base_vm": cfg.base_vm,
            "keep_secure_boot": keep_secure_boot,
            "run_dir": str(run_dir),
            "started": False,
            "test_signing_requested": False,
            "test_signing_verified": None,
            "secure_boot": None,
        }
        want_signing = cfg.enable_test_signing if test_signing is None else test_signing
        if keep_secure_boot and want_signing:
            # Secure Boot stays on, so testsigning cannot be enabled.
            want_signing = False
        summary["test_signing_requested"] = want_signing
        try:
            base = self.utm.find(cfg.base_vm)
            if not base:
                raise LabError(f"base VM '{cfg.base_vm}' is missing; run `vmctl clone-base` first")
            if base.status == "started":
                raise LabError(f"base VM '{cfg.base_vm}' is running; stop it first: `vmctl stop --vm base`")

            work = self.utm.find(cfg.work_vm)
            if work:
                guard_delete_work(cfg, cfg.work_vm)
                if work.status == "started":
                    r = self.utm.stop(cfg.work_vm, mode="kill")
                    rec.add("stop-work", r)
                    deadline = time.monotonic() + 30
                    while time.monotonic() < deadline and self.utm.status(cfg.work_vm) == "started":
                        time.sleep(1.0)
                    if self.utm.status(cfg.work_vm) == "started":
                        raise LabError(f"could not stop work VM '{cfg.work_vm}'")
                r = self.utm.delete(cfg.work_vm)
                rec.add("delete-work", r)
                if not r.ok:
                    out, err = r.text()
                    raise LabError(f"failed to delete work VM: {(err or out).strip()}")
                if self.utm.find(cfg.work_vm):
                    raise LabError(f"work VM '{cfg.work_vm}' still listed after delete")

            free_before = self.ensure_disk()
            rec.info("disk-before", free_gib=free_before)

            r = self.utm.clone(cfg.base_vm, cfg.work_vm, timeout=900)
            rec.add("clone-work", r)
            if not r.ok:
                out, err = r.text()
                raise LabError(f"utmctl clone base->work failed: {(err or out).strip()}")

            bundle = self.utm.bundle_path(cfg.work_vm)
            if not bundle:
                raise LabError(f"cloned work bundle not found at expected UTM documents path")
            disable_sb = cfg.disable_secure_boot and not keep_secure_boot
            # The work clone keeps the base's unique NIC MAC (the base has its
            # own MAC, distinct from the source VM) so on-disk config, UTM's
            # in-memory cache and QEMU's command line all agree.
            changes = patch_work_config(
                bundle,
                disable_secure_boot=disable_sb,
                keyless_vars_template=cfg.keyless_vars_path if disable_sb else None,
            )
            rec.info("patch-work-config", changes=changes, disable_secure_boot=disable_sb)
            summary["config_changes"] = changes
            rec.info("disk-after-clone", free_gib=free_gib(cfg.repo_root))

            if start:
                r = self.utm.start(cfg.work_vm, timeout=120)
                rec.add("start-work", r)
                if not r.ok:
                    out, err = r.text()
                    raise LabError(f"failed to start work VM: {(err or out).strip()}")
                waited = self.wait_agent(cfg.work_vm, timeout or cfg.start_timeout_s)
                rec.info("wait-agent", agent_wait_s=waited)
                summary["started"] = True
                summary["agent_wait_s"] = waited

                if want_signing:
                    r = self.utm.exec(cfg.work_vm, ["bcdedit.exe", "/set", "testsigning", "on"], timeout=60)
                    rec.add("bcdedit-set-testsigning", r)
                    if not r.ok:
                        out, err = r.text()
                        raise LabError(f"bcdedit /set testsigning on failed: {(err or out).strip()}")
                    new_boot = self.reboot_and_wait(cfg.work_vm, cfg.reboot_timeout_s)
                    rec.info("reboot-complete", boot_time=new_boot)
                    r = self.utm.exec(cfg.work_vm, ["bcdedit.exe", "/enum", "{current}"], timeout=60)
                    rec.add("bcdedit-verify", r)
                    out, _ = r.text()
                    verified = any(
                        ln.strip().lower().startswith("testsigning") and "yes" in ln.lower()
                        for ln in out.splitlines()
                    )
                    summary["test_signing_verified"] = verified
                    if not verified:
                        raise LabError("test signing did not verify as enabled after reboot (see bcdedit-verify step)")

                probe = "try { 'SecureBoot=' + (Confirm-SecureBootUEFI) } catch { 'SecureBoot=ERROR: ' + $_.Exception.Message }"
                r = self.utm.exec(cfg.work_vm, ["powershell.exe", "-NoProfile", "-Command", probe], timeout=60)
                rec.add("secure-boot-probe", r)
                out, _ = r.text()
                summary["secure_boot"] = out.strip()
            return summary
        finally:
            (run_dir / "meta.json").write_text(
                json.dumps({"schema": 1, "kind": "reset", "label": label, "vm": cfg.work_vm, **summary, **rec.as_dict()}, indent=2) + "\n",
                encoding="utf-8",
            )
