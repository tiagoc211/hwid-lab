"""vmctl: command-line control plane for the hwid-lab disposable VMs."""

from __future__ import annotations

import functools
import json
import re
import shutil
import sys
import time
from pathlib import Path
from typing import Any, Callable

import click
from rich.console import Console
from rich.table import Table

from . import __version__
from .baseline import diff_baselines, format_value, load_baseline
from .lab import (
    GuardError,
    Lab,
    LabConfig,
    LabError,
    du_bytes,
    free_gib,
    human_bytes,
    load_config,
    resolve_any_vm,
    utc_iso,
)
from .utm import UtmError

console = Console()
err_console = Console(stderr=True)


def handle_errors(fn: Callable[..., Any]) -> Callable[..., Any]:
    @functools.wraps(fn)
    def wrapper(*args: Any, **kwargs: Any) -> Any:
        try:
            return fn(*args, **kwargs)
        except click.ClickException:
            raise
        except (LabError, UtmError) as exc:
            raise click.ClickException(str(exc)) from exc

    return wrapper


def _cfg() -> LabConfig:
    return load_config()


def _emit_result(result_out: str, result_err: str, *, run_dir: Path | None = None, show_run_dir: bool = False) -> None:
    if result_out:
        click.echo(result_out, nl=not result_out.endswith("\n"))
    if result_err:
        click.echo(result_err, nl=not result_err.endswith("\n"), err=True)
    if show_run_dir and run_dir is not None:
        click.echo(f"run: {run_dir}", err=True)


@click.group(context_settings={"help_option_names": ["-h", "--help"]})
@click.version_option(__version__, prog_name="vmctl")
def main() -> None:
    """Control disposable Windows ARM64 VMs for hwid-lab via UTM's utmctl."""


# ---------------------------------------------------------------------------
# Inspection
# ---------------------------------------------------------------------------

@main.command()
@click.pass_context
@handle_errors
def doctor(ctx: click.Context) -> None:
    """Check host tooling, VM inventory, disk headroom and run-log size."""
    cfg = _cfg()
    lab = Lab(cfg)
    ok = True

    table = Table(title="vmctl doctor", show_lines=False)
    table.add_column("Check")
    table.add_column("Value")
    table.add_column("Status")

    def add(check: str, value: str, status: str) -> None:
        style = {"OK": "green", "WARN": "yellow", "FAIL": "red"}.get(status, "")
        table.add_row(check, value, f"[{style}]{status}[/]" if style else status)

    add("repo root", str(cfg.repo_root), "OK")
    add("python env", sys.prefix, "OK")
    free = free_gib(cfg.repo_root)
    add("host free space", f"{free:.1f} GiB (minimum {cfg.min_free_gib:.1f} GiB)", "OK" if free >= cfg.min_free_gib else "FAIL")
    if free < cfg.min_free_gib:
        ok = False

    if not cfg.utmctl.exists():
        add("utmctl", f"missing at {cfg.utmctl}", "FAIL")
        ok = False
        console.print(table)
        ctx.exit(1)
    try:
        version = lab.utm.version()
        add("utmctl", f"v{version} ({cfg.utmctl})", "OK")
    except UtmError as exc:
        add("utmctl", str(exc), "FAIL")
        ok = False
        console.print(table)
        ctx.exit(1)

    vms = {vm.name: vm for vm in lab.utm.list_vms()}
    for role, name in (("source (read-only)", cfg.source_vm), ("base", cfg.base_vm), ("work", cfg.work_vm)):
        vm = vms.get(name)
        bundle = lab.utm.bundle_path(name)
        size = human_bytes(du_bytes(bundle)) if bundle else "-"
        if vm is None:
            status = "FAIL" if role.startswith("source") else "WARN"
            if role.startswith("source"):
                ok = False
            add(f"vm {role}", f"'{name}' not found", status)
        else:
            add(f"vm {role}", f"'{name}' [{vm.status}] bundle {size}", "OK")

    run_dirs = [p for p in cfg.runs_dir.iterdir() if p.is_dir() and re.match(r"^\d{8}T\d{6}Z-", p.name)] if cfg.runs_dir.exists() else []
    add("run logs", f"{len(run_dirs)} runs, {human_bytes(du_bytes(cfg.runs_dir))} (prune_keep={cfg.prune_keep})", "OK")

    console.print(table)
    ctx.exit(0 if ok else 1)


@main.command("list")
@handle_errors
def cmd_list() -> None:
    """List all UTM virtual machines."""
    lab = Lab(_cfg())
    table = Table("UUID", "Status", "Name")
    for vm in lab.utm.list_vms():
        table.add_row(vm.uuid, vm.status, vm.name)
    console.print(table)


@main.command()
@click.option("--vm", "vm_key", type=click.Choice(["work", "base", "source"]), default=None, help="Show only one VM (default: all three lab roles).")
@handle_errors
def status(vm_key: str | None) -> None:
    """Show lab VM role, status, IP addresses and bundle size."""
    cfg = _cfg()
    lab = Lab(cfg)
    keys = [vm_key] if vm_key else ["source", "base", "work"]
    table = Table("Role", "Name", "Exists", "Status", "IPs", "Bundle")
    for key in keys:
        try:
            name = resolve_any_vm(cfg, key)
        except GuardError:
            name = cfg.source_vm
        state = lab.vm_state(name)
        table.add_row(
            key,
            name,
            "yes" if state["exists"] else "no",
            state["status"] or "-",
            ", ".join(state["ip"]) if state["ip"] else "-",
            human_bytes(state["bundle_bytes"]) if state["exists"] else "-",
        )
    console.print(table)


@main.command()
@handle_errors
def disk() -> None:
    """Show host free space and disk used by the lab's VM bundles and logs."""
    cfg = _cfg()
    lab = Lab(cfg)
    table = Table("Item", "Size / Free")
    table.add_row("host free (repo volume)", f"{free_gib(cfg.repo_root):.1f} GiB")
    for role, name in (("source VM", cfg.source_vm), ("base VM", cfg.base_vm), ("work VM", cfg.work_vm)):
        bundle = lab.utm.bundle_path(name)
        table.add_row(f"{role} bundle", human_bytes(du_bytes(bundle)) if bundle else "(absent)")
    table.add_row("runs/", human_bytes(du_bytes(cfg.runs_dir)))
    table.add_row(".conda/", human_bytes(du_bytes(cfg.repo_root / ".conda")))
    console.print(table)


@main.command("logs")
@click.option("--last", "last_n", type=int, default=10, show_default=True)
@handle_errors
def logs(last_n: int) -> None:
    """List the most recent run-log directories."""
    cfg = _cfg()
    entries = _run_dirs(cfg)  # newest first
    if not entries:
        click.echo("no runs yet")
        return
    for entry in entries[:last_n]:
        meta = _read_meta(entry)
        cmd = meta.get("guest_command")
        if cmd:
            note = " ".join(str(c) for c in cmd)
        else:
            note = str(meta.get("guest_path") or meta.get("label") or "")
        if len(note) > 100:
            note = note[:97] + "..."
        rc = meta.get("exit_code", "-")
        rc_text = f"{rc}{'(timeout)' if meta.get('timed_out') else ''}"
        dur = meta.get("duration_s", meta.get("elapsed_s", 0))
        click.echo(f"{entry.name}  {meta.get('kind', '?')}  rc={rc_text}  {dur}s  {note}".rstrip())


def _run_dirs(cfg: LabConfig) -> list[Path]:
    if not cfg.runs_dir.exists():
        return []
    return sorted(
        [p for p in cfg.runs_dir.iterdir() if p.is_dir() and re.match(r"^\d{8}T\d{6}Z-", p.name)],
        key=lambda p: p.name,
        reverse=True,
    )


def _read_meta(run_dir: Path) -> dict[str, Any]:
    meta_path = run_dir / "meta.json"
    if not meta_path.exists():
        return {}
    try:
        return json.loads(meta_path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError):
        return {}


@main.command()
@click.option("--keep", type=int, default=None, help="Number of newest runs to keep (default: prune_keep in lab.yaml).")
@click.option("--max-age-days", type=float, default=None, help="Also delete runs older than this many days.")
@click.option("--dry-run", is_flag=True, help="Show what would be deleted.")
@click.option("--yes", is_flag=True, help="Accepted for non-interactive scripts; prune never prompts.")
@handle_errors
def prune(keep: int | None, max_age_days: float | None, dry_run: bool, yes: bool) -> None:
    """Delete old run-log directories under runs/."""
    cfg = _cfg()
    entries = _run_dirs(cfg)
    keep_n = cfg.prune_keep if keep is None else max(0, keep)
    cutoff = time.time() - max_age_days * 86400 if max_age_days is not None else None
    victims: list[Path] = []
    for idx, entry in enumerate(entries):
        if idx >= keep_n:
            victims.append(entry)
        elif cutoff is not None and entry.stat().st_mtime < cutoff:
            victims.append(entry)
    if not victims:
        click.echo(f"nothing to prune ({len(entries)} runs, keeping {min(keep_n, len(entries))})")
        return
    freed = 0
    for victim in victims:
        size = du_bytes(victim)
        freed += size
        if not dry_run:
            shutil.rmtree(victim)
        click.echo(f"{'would delete' if dry_run else 'deleted'} {victim.name} ({human_bytes(size)})")
    click.echo(f"{'would free' if dry_run else 'freed'} {human_bytes(freed)}")


# ---------------------------------------------------------------------------
# Base image
# ---------------------------------------------------------------------------

@main.command("clone-base")
@click.option("--force", is_flag=True, help="Delete and recreate the base VM if it already exists.")
@click.option(
    "--stop-source-briefly",
    is_flag=True,
    help="Stop the source VM for the duration of the clone (utmctl requires it stopped), then restart it.",
)
@handle_errors
def clone_base(force: bool, stop_source_briefly: bool) -> None:
    """Clone the source VM into the pristine base VM (source left as it was)."""
    cfg = _cfg()
    lab = Lab(cfg)
    if stop_source_briefly:
        click.echo(f"stopping '{cfg.source_vm}' briefly; it will be restarted after the clone", err=True)
    result = lab.clone_base(force=force, stop_source_briefly=stop_source_briefly)
    click.echo(
        f"cloned '{result['source']}' ({result['source_status']}) -> '{result['base']}' "
        f"| mac {result['mac']} | bundle {human_bytes(result['bundle_bytes'])} | host free {result['free_before_gib']:.1f} -> {result['free_after_gib']:.1f} GiB"
        + (" | source restarted" if result.get("source_restarted") else "")
    )


# ---------------------------------------------------------------------------
# Work VM lifecycle
# ---------------------------------------------------------------------------

@main.command()
@click.option("--keep-secure-boot", is_flag=True, help="Keep the base UEFI variable store: Secure Boot on, no test signing.")
@click.option("--test-signing/--no-test-signing", "test_signing", default=None, help="Override work.enable_test_signing.")
@click.option("--no-start", is_flag=True, help="Prepare the clone but leave it stopped.")
@click.option("--timeout", type=float, default=None, help="Seconds to wait for the guest agent (default: start_timeout_s).")
@handle_errors
def reset(keep_secure_boot: bool, test_signing: bool | None, no_start: bool, timeout: float | None) -> None:
    """Destroy the work VM and recreate it from the pristine base clone."""
    cfg = _cfg()
    lab = Lab(cfg)
    click.echo(f"resetting '{cfg.work_vm}' from '{cfg.base_vm}' ...", err=True)
    summary = lab.reset_work(keep_secure_boot=keep_secure_boot, test_signing=test_signing, start=not no_start, timeout=timeout)
    cfg_changes = summary.get("config_changes") or {}
    click.echo(f"work VM: {summary['work_vm']} (fresh clone of {summary['base_vm']})")
    if cfg_changes:
        click.echo("config changes: " + ", ".join(sorted(cfg_changes)))
    if summary.get("started"):
        click.echo(f"guest agent ready after {summary['agent_wait_s']}s")
        if summary.get("test_signing_requested"):
            click.echo(f"test signing verified: {summary.get('test_signing_verified')}")
        if summary.get("secure_boot"):
            click.echo(f"secure boot probe: {summary['secure_boot']}")
    else:
        click.echo("clone prepared, left stopped")
    click.echo(f"run: {summary['run_dir']}")


@main.command()
@click.option("--vm", "vm_key", type=click.Choice(["work", "base"]), default="work", show_default=True)
@click.option("--no-wait", is_flag=True, help="Do not wait for the guest agent.")
@click.option("--timeout", type=float, default=None, help="Seconds to wait for the guest agent.")
@handle_errors
def start(vm_key: str, no_wait: bool, timeout: float | None) -> None:
    """Start a lab VM and wait until the guest agent answers."""
    lab = Lab(_cfg())
    result = lab.start_vm(vm_key, wait=not no_wait, timeout=timeout)
    if result.get("already_running"):
        click.echo(f"'{result['vm']}' already running" + (f", agent ready (waited {result['agent_wait_s']}s)" if result.get("agent_wait_s") is not None else ""))
    else:
        click.echo(f"started '{result['vm']}'" + (f", agent ready after {result['agent_wait_s']}s" if result.get("agent_wait_s") is not None else ""))


@main.command()
@click.option("--vm", "vm_key", type=click.Choice(["work", "base"]), default="work", show_default=True)
@click.option("--kill", "mode", flag_value="kill", help="Kill the VM process immediately.")
@click.option("--request", "mode", flag_value="request", help="Ask Windows to shut down (escalates to kill after 30s).")
@click.option("--force", "mode", flag_value="force", default=True, help="Power off the VM (default).")
@handle_errors
def stop(vm_key: str, mode: str) -> None:
    """Stop a lab VM."""
    lab = Lab(_cfg())
    result = lab.stop_vm(vm_key, mode=mode)
    if result.get("already_stopped"):
        click.echo(f"'{result['vm']}' already {result['status']}")
    else:
        click.echo(f"stopped '{result['vm']}' ({result.get('mode', mode)})")


# ---------------------------------------------------------------------------
# Guest interaction
# ---------------------------------------------------------------------------

@main.command("exec", context_settings={"ignore_unknown_options": True, "allow_extra_args": True})
@click.option("--vm", "vm_key", type=click.Choice(["work", "base"]), default="work", show_default=True)
@click.option("--timeout", type=float, default=None, help="Seconds before the utmctl process group is killed.")
@click.option("--label", default=None, help="Run-log label (default derived from the program name).")
@click.option("--show-run-dir", is_flag=True, help="Print the run-log directory to stderr.")
@click.argument("argv", nargs=-1, type=click.UNPROCESSED)
@handle_errors
def cmd_exec(vm_key: str, timeout: float | None, label: str | None, show_run_dir: bool, argv: tuple[str, ...]) -> None:
    """Run a command in the guest as SYSTEM via the QEMU guest agent.

    Example: vmctl exec -- cmd.exe /c ver
    """
    if not argv:
        raise click.UsageError("provide a command, e.g. `vmctl exec -- cmd.exe /c ver`")
    cfg = _cfg()
    lab = Lab(cfg)
    run_dir, result, _ = lab.exec_logged(vm_key, list(argv), timeout=timeout, label=label)
    out, err = result.text()
    _emit_result(out, err, run_dir=run_dir, show_run_dir=show_run_dir)
    if result.timed_out:
        click.echo(f"error: guest command timed out after {timeout or cfg.exec_timeout_s}s; process group killed", err=True)
        sys.exit(124)
    sys.exit(result.returncode)


@main.command()
@click.option("--vm", "vm_key", type=click.Choice(["work", "base"]), default="work", show_default=True)
@click.option("--show-run-dir", is_flag=True)
@click.argument("local_path", type=click.Path(exists=True, dir_okay=False, path_type=Path))
@click.argument("guest_path")
@handle_errors
def push(vm_key: str, show_run_dir: bool, local_path: Path, guest_path: str) -> None:
    """Upload a local file into the guest (via stdin of utmctl file push)."""
    lab = Lab(_cfg())
    run_dir, result, _ = lab.push_file(vm_key, local_path, guest_path)
    out, err = result.text()
    _emit_result(out, err, run_dir=run_dir, show_run_dir=show_run_dir)
    if not result.ok:
        sys.exit(result.returncode or 1)
    click.echo(f"pushed {local_path.name} ({local_path.stat().st_size} bytes) -> {guest_path}")


@main.command()
@click.option("--vm", "vm_key", type=click.Choice(["work", "base"]), default="work", show_default=True)
@click.option("--show-run-dir", is_flag=True)
@click.argument("guest_path")
@click.argument("local_path", type=click.Path(dir_okay=False, path_type=Path))
@handle_errors
def pull(vm_key: str, show_run_dir: bool, guest_path: str, local_path: Path) -> None:
    """Download a guest file to the host."""
    lab = Lab(_cfg())
    run_dir, result, _ = lab.pull_file(vm_key, guest_path, local_path)
    out, err = result.text()
    if not result.ok:
        _emit_result(out, err, run_dir=run_dir, show_run_dir=show_run_dir)
        sys.exit(result.returncode or 1)
    if show_run_dir:
        click.echo(f"run: {run_dir}", err=True)
    click.echo(f"pulled {guest_path} -> {local_path} ({local_path.stat().st_size if local_path.exists() else 0} bytes)")


@main.command("run-ps", context_settings={"ignore_unknown_options": True, "allow_extra_args": True})
@click.option("--vm", "vm_key", type=click.Choice(["work", "base"]), default="work", show_default=True)
@click.option("--timeout", type=float, default=None)
@click.option("--label", default=None)
@click.option("--show-run-dir", is_flag=True)
@click.argument("script", type=click.Path(exists=True, dir_okay=False, path_type=Path))
@click.argument("extra", nargs=-1, type=click.UNPROCESSED)
@handle_errors
def run_ps(vm_key: str, timeout: float | None, label: str | None, show_run_dir: bool, script: Path, extra: tuple[str, ...]) -> None:
    """Push a local PowerShell script and execute it in the guest."""
    cfg = _cfg()
    lab = Lab(cfg)
    run_dir, result, _, _ = lab.run_ps_script(vm_key, script, extra_args=list(extra), timeout=timeout, label=label)
    out, err = result.text()
    _emit_result(out, err, run_dir=run_dir, show_run_dir=show_run_dir)
    if result.timed_out:
        click.echo(f"error: script timed out after {timeout or cfg.exec_timeout_s}s; process group killed", err=True)
        sys.exit(124)
    sys.exit(result.returncode)


@main.command()
@click.option("--vm", "vm_key", type=click.Choice(["work", "base"]), default="work", show_default=True)
@click.option("--out", "out_path", type=click.Path(dir_okay=False, path_type=Path), default=None, help="Also save the JSON report here.")
@handle_errors
def health(vm_key: str, out_path: Path | None) -> None:
    """Push and run lab/Health.ps1 in the guest; save and print its JSON report."""
    cfg = _cfg()
    lab = Lab(cfg)
    if not cfg.health_script.exists():
        raise LabError(f"health script missing: {cfg.health_script}")
    run_dir, result, _, _ = lab.run_ps_script(vm_key, cfg.health_script, timeout=120, label="health")
    out, err = result.text()
    if err:
        click.echo(err, nl=not err.endswith("\n"), err=True)
    if result.ok:
        try:
            report = json.loads(out)
        except json.JSONDecodeError as exc:
            raise LabError(f"Health.ps1 output was not valid JSON: {exc}") from exc
        payload = json.dumps(report, indent=2) + "\n"
        (run_dir / "health.json").write_text(payload, encoding="utf-8")
        (cfg.runs_dir / "last-health.json").write_text(payload, encoding="utf-8")
        if out_path is not None:
            out_path.parent.mkdir(parents=True, exist_ok=True)
            out_path.write_text(payload, encoding="utf-8")
        click.echo(payload, nl=False)
    else:
        _emit_result(out, "", run_dir=run_dir)
        if result.timed_out:
            sys.exit(124)
        sys.exit(result.returncode or 1)


@main.command("capture-baseline")
@click.option("--vm", "vm_key", type=click.Choice(["work", "base"]), default="work", show_default=True)
@click.option("--out", "out_path", type=click.Path(dir_okay=False, path_type=Path), default=None, help="Also save the JSON baseline here.")
@click.option("--timeout", type=float, default=180, show_default=True)
@handle_errors
def capture_baseline(vm_key: str, out_path: Path | None, timeout: float) -> None:
    """Push and run lab/capture-baseline.ps1; save and print the identifier JSON.

    The JSON is stored in the run directory (baseline.json) and copied to
    runs/last-baseline.json, plus --out when given. Stdout is pure JSON.
    """
    cfg = _cfg()
    lab = Lab(cfg)
    if not cfg.baseline_script.exists():
        raise LabError(f"baseline script missing: {cfg.baseline_script}")
    run_dir, result, _, _ = lab.run_ps_script(vm_key, cfg.baseline_script, timeout=timeout, label="capture-baseline")
    out, err = result.text()
    if err:
        click.echo(err, nl=not err.endswith("\n"), err=True)
    if result.ok:
        try:
            report = json.loads(out.lstrip("\ufeff"))
        except json.JSONDecodeError as exc:
            raise LabError(f"capture-baseline.ps1 output was not valid JSON: {exc}") from exc
        if not isinstance(report, dict):
            raise LabError("capture-baseline.ps1 output was not a JSON object")
        payload = json.dumps(report, indent=2) + "\n"
        (run_dir / "baseline.json").write_text(payload, encoding="utf-8")
        (cfg.runs_dir / "last-baseline.json").write_text(payload, encoding="utf-8")
        if out_path is not None:
            out_path.parent.mkdir(parents=True, exist_ok=True)
            out_path.write_text(payload, encoding="utf-8")
        click.echo(payload, nl=False)
        click.echo(f"run: {run_dir}", err=True)
    else:
        _emit_result(out, "", run_dir=run_dir)
        if result.timed_out:
            sys.exit(124)
        sys.exit(result.returncode or 1)


@main.command("diff-baseline")
@click.argument("before", type=click.Path(exists=True, dir_okay=False, path_type=Path))
@click.argument("after", type=click.Path(exists=True, dir_okay=False, path_type=Path))
@click.option(
    "--include-volatile",
    is_flag=True,
    help="Include utc, os lastBootUTC, the arp neighbor cache and network ifIndex.",
)
@click.option("--json", "as_json", is_flag=True, help="Print changes as JSON.")
@click.option("--exit-code", is_flag=True, help="Exit 1 when differences exist.")
@handle_errors
def diff_baseline(before: Path, after: Path, include_volatile: bool, as_json: bool, exit_code: bool) -> None:
    """Compare two identifier baselines and list changed/added/removed paths."""
    try:
        old = load_baseline(before)
        new = load_baseline(after)
    except ValueError as exc:
        raise LabError(str(exc)) from exc
    changes = diff_baselines(old, new, include_volatile=include_volatile)
    if as_json:
        click.echo(json.dumps({"before": str(before), "after": str(after), "changes": changes}, indent=2))
    elif not changes:
        suffix = "" if include_volatile else " (volatile fields ignored: utc, os lastBootUTC, arp, network ifIndex)"
        click.echo(f"no differences{suffix}")
    else:
        table = Table("Path", "Before", "After", "Kind")
        for ch in changes:
            table.add_row(ch["path"], format_value(ch["before"]), format_value(ch["after"]), ch["kind"])
        console.print(table)
        click.echo(f"{len(changes)} difference(s)")
    if exit_code and changes:
        sys.exit(1)


if __name__ == "__main__":
    main()
