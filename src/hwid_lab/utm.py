"""Thin, timeout-safe wrapper around UTM's ``utmctl`` CLI.

Every child runs in its own process group and is killed as a group on timeout,
so a wedged utmctl/QEMU-GA call can never leak a process or hang the agent loop.
"""

from __future__ import annotations

import os
import signal
import subprocess
import time
from dataclasses import dataclass
from pathlib import Path


class UtmError(RuntimeError):
    """Raised when utmctl fails in a way the caller cannot ignore."""


@dataclass
class CmdResult:
    argv: list[str]
    returncode: int
    stdout: str | bytes
    stderr: str | bytes
    duration_s: float
    timed_out: bool = False

    @property
    def ok(self) -> bool:
        return self.returncode == 0 and not self.timed_out

    def text(self) -> tuple[str, str]:
        out = self.stdout.decode("utf-8", "replace") if isinstance(self.stdout, bytes) else self.stdout
        err = self.stderr.decode("utf-8", "replace") if isinstance(self.stderr, bytes) else self.stderr
        return out, err


@dataclass
class VmInfo:
    uuid: str
    status: str
    name: str


def parse_vm_list(output: str) -> list[VmInfo]:
    """Parse ``utmctl list`` output: ``UUID  Status  Name (may contain spaces)``."""
    vms: list[VmInfo] = []
    for raw in output.splitlines():
        line = raw.strip()
        if not line or line.startswith("UUID"):
            continue
        parts = line.split(None, 2)
        if len(parts) == 3:
            vms.append(VmInfo(uuid=parts[0], status=parts[1], name=parts[2]))
    return vms


def _terminate_group(proc: subprocess.Popen, grace_s: float = 3.0) -> None:
    """Terminate a child's process group, escalating to SIGKILL."""
    try:
        os.killpg(proc.pid, signal.SIGTERM)
    except ProcessLookupError:
        return
    deadline = time.monotonic() + grace_s
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            return
        time.sleep(0.05)
    try:
        os.killpg(proc.pid, signal.SIGKILL)
    except ProcessLookupError:
        pass


def run_argv(
    argv: list[str],
    *,
    timeout: float | None = None,
    input_bytes: bytes | None = None,
    text: bool = True,
) -> CmdResult:
    """Run ``argv`` in its own session; kill the whole group on timeout."""
    started = time.monotonic()
    proc = subprocess.Popen(
        argv,
        stdin=subprocess.PIPE if input_bytes is not None else subprocess.DEVNULL,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        start_new_session=True,
    )
    timed_out = False
    try:
        out_b, err_b = proc.communicate(input=input_bytes, timeout=timeout)
    except subprocess.TimeoutExpired:
        timed_out = True
        _terminate_group(proc)
        out_b, err_b = proc.communicate()
    duration = time.monotonic() - started
    out_b = out_b if out_b is not None else b""
    err_b = err_b if err_b is not None else b""
    if text:
        stdout: str | bytes = out_b.decode("utf-8", "replace")
        stderr: str | bytes = err_b.decode("utf-8", "replace")
    else:
        stdout, stderr = out_b, err_b
    rc = proc.returncode if proc.returncode is not None else (124 if timed_out else 1)
    return CmdResult(
        argv=list(argv),
        returncode=rc,
        stdout=stdout,
        stderr=stderr,
        duration_s=duration,
        timed_out=timed_out,
    )


class Utm:
    """Direct mapping of the utmctl subcommands used by the lab."""

    def __init__(self, utmctl_path: str | os.PathLike[str], documents_dir: str | os.PathLike[str] | None = None):
        self.utmctl = Path(utmctl_path)
        self.documents_dir = Path(documents_dir).expanduser() if documents_dir else default_documents_dir()

    # -- plumbing ---------------------------------------------------------
    def _argv(self, *args: object) -> list[str]:
        return [str(self.utmctl), *[str(a) for a in args]]

    def _run(self, *args: object, timeout: float = 60, input_bytes: bytes | None = None, text: bool = True) -> CmdResult:
        if not self.utmctl.exists():
            raise UtmError(f"utmctl not found at {self.utmctl}")
        return run_argv(self._argv(*args), timeout=timeout, input_bytes=input_bytes, text=text)

    def bundle_path(self, name: str) -> Path | None:
        candidate = self.documents_dir / f"{name}.utm"
        return candidate if candidate.exists() else None

    # -- queries ----------------------------------------------------------
    def version(self) -> str:
        r = self._run("version", timeout=15)
        out, err = r.text()
        if not r.ok:
            raise UtmError(f"utmctl version failed: {(err or out).strip()}")
        return out.strip() or err.strip()

    def list_vms(self) -> list[VmInfo]:
        r = self._run("list", timeout=20)
        out, err = r.text()
        if not r.ok:
            raise UtmError(f"utmctl list failed (rc={r.returncode}): {(err or out).strip()}")
        return parse_vm_list(out)

    def find(self, name: str) -> VmInfo | None:
        for vm in self.list_vms():
            if vm.name == name:
                return vm
        return None

    def status(self, name: str) -> str | None:
        """Return ``started``/``stopped``/``suspended``/... or None if missing."""
        if self.find(name) is None:
            return None
        r = self._run("status", name, timeout=20)
        out, err = r.text()
        if not r.ok:
            return None
        return out.strip() or err.strip() or None

    def ip_addresses(self, name: str, timeout: float = 15) -> list[str]:
        r = self._run("ip-address", name, timeout=timeout)
        out, _ = r.text()
        if not r.ok:
            return []
        return [ln.strip() for ln in out.splitlines() if ln.strip()]

    # -- lifecycle --------------------------------------------------------
    def clone(self, source: str, name: str, timeout: float = 900) -> CmdResult:
        return self._run("clone", source, "--name", name, timeout=timeout)

    def delete(self, name: str, timeout: float = 120) -> CmdResult:
        return self._run("delete", name, timeout=timeout)

    def start(self, name: str, timeout: float = 120) -> CmdResult:
        return self._run("start", name, timeout=timeout)

    def stop(self, name: str, mode: str = "force", timeout: float = 120) -> CmdResult:
        flag = {"force": "--force", "kill": "--kill", "request": "--request"}.get(mode)
        if flag is None:
            raise ValueError(f"unknown stop mode: {mode}")
        return self._run("stop", name, flag, timeout=timeout)

    # -- guest interaction ------------------------------------------------
    def exec(self, name: str, argv: list[str], *, timeout: float = 120) -> CmdResult:
        """Run a command in the guest via the QEMU guest agent (as SYSTEM)."""
        return self._run("exec", name, "--cmd", *argv, timeout=timeout)

    def push_bytes(self, name: str, guest_path: str, data: bytes, *, timeout: float = 120) -> CmdResult:
        return self._run("file", "push", name, guest_path, timeout=timeout, input_bytes=data)

    def pull_bytes(self, name: str, guest_path: str, *, timeout: float = 120) -> CmdResult:
        return self._run("file", "pull", name, guest_path, timeout=timeout, text=False)


def default_documents_dir() -> Path:
    """Where sandboxed UTM 5 stores VM bundles on macOS."""
    return Path.home() / "Library/Containers/com.utmapp.UTM/Data/Documents"
