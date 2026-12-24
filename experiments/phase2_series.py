#!/usr/bin/env python3
"""Phase 2 end-to-end series in the disposable work VM.

Runs from the repo root (``$LAB``) with the repo-local env:

    ./.conda/bin/python experiments/phase2_series.py

What it does (all inside ``HWID Lab Work``, never the base or source VM):

1. ``vmctl reset`` to a fresh work clone; health + read-only baseline capture.
2. Push + compile ``lab/HwidCtl.cpp`` with MSVC ARM64 and run its selftest.
3. Cycle 1: ``HwidCtl apply --seed ...`` -> capture -> conflict check ->
   reboot -> capture (5 expected identifier changes) -> ``HwidCtl restore`` ->
   capture -> reboot -> capture (zero differences vs before).
4. Failure injection: ``HWIDCTL_FAIL_AFTER=4`` makes apply fail after the
   volume write; the journal rollback must restore registry + VBR serial and
   leave the baseline identical.
5. Cycle 2: apply again -> reboot -> capture -> ``vmctl reset`` WITHOUT
   restore -> capture; only the new clone's SMBIOS System UUID may differ and
   the journal file must be gone.

Writes ``runs/<stamp>-phase2-series/summary.txt`` and ``meta.json`` and exits
nonzero if any expectation fails.
"""

from __future__ import annotations

import json
import sys
import time
import traceback
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "src"))

from hwid_lab.baseline import diff_baselines  # noqa: E402
from hwid_lab.lab import Lab, load_config, new_run_dir, utc_iso  # noqa: E402

GUEST_EXE = r"C:\ProgramData\hwidlab\hwidctl.exe"
GUEST_JOURNAL = r"C:\ProgramData\hwidlab\hwidctl-journal.tsv"

SEED_CYCLE1 = "phase2-series-cycle1"
SEED_FAIL = "phase2-series-fail4"
SEED_CYCLE2 = "phase2-series-cycle2"

PRE_REBOOT_CHANGED = sorted(
    [
        "registry.value.hardwareProfileGuid",
        "registry.value.machineGuid",
        "registry.value.telemetryMachineId",
        "volumeBootSectors.value[0].serial64",
    ]
)
POST_REBOOT_CHANGED = sorted(
    PRE_REBOOT_CHANGED + ["volumes.value[0].serialNumber"]
)
EXPECTED_JOURNAL_RECORDS = 5


class SeriesFailure(AssertionError):
    pass


def expect(condition: bool, message: str) -> None:
    if not condition:
        raise SeriesFailure(message)


def rel(path: Path | str) -> str:
    p = Path(path).resolve()
    try:
        return str(p.relative_to(ROOT)) + "/"
    except ValueError:
        return str(p)


def change_list(before: dict[str, Any], after: dict[str, Any], *, volatile: bool = False) -> list[dict[str, Any]]:
    return diff_baselines(before, after, include_volatile=volatile)


def change_paths(before: dict[str, Any], after: dict[str, Any], *, volatile: bool = False) -> list[str]:
    return sorted(c["path"] for c in change_list(before, after, volatile=volatile))


def describe(changes: list[dict[str, Any]]) -> str:
    if not changes:
        return "none"
    return "; ".join(f"{c['path']}: {c['before']} -> {c['after']}" for c in changes)


def main() -> int:
    cfg = load_config()
    lab = Lab(cfg)
    started_utc = utc_iso()
    t_start = time.monotonic()
    run_dir = new_run_dir(cfg.runs_dir, "phase2-series")
    lines: list[str] = []
    steps: list[dict[str, Any]] = []
    verdict = "FAIL"
    error_text: str | None = None

    def log(text: str) -> None:
        print(text, flush=True)
        lines.append(text)

    def step(name: str, **info: Any) -> None:
        steps.append({"step": name, **info})

    def health(label: str) -> tuple[dict[str, Any], Path]:
        rdir, result, _, _ = lab.run_ps_script("work", cfg.health_script, timeout=120, label="health")
        out, err = result.text()
        expect(result.ok, f"health[{label}] failed rc={result.returncode}: {(err or out).strip()}")
        data = json.loads(out.lstrip("\ufeff"))
        payload = json.dumps(data, indent=2) + "\n"
        (rdir / "health.json").write_text(payload, encoding="utf-8")
        (cfg.runs_dir / "last-health.json").write_text(payload, encoding="utf-8")
        return data, rdir

    def capture(name: str) -> tuple[dict[str, Any], Path, Path]:
        rdir, result, _, _ = lab.run_ps_script("work", cfg.baseline_script, timeout=180, label="capture-baseline")
        out, err = result.text()
        expect(result.ok, f"capture[{name}] failed rc={result.returncode}: {(err or out).strip()}")
        data = json.loads(out.lstrip("\ufeff"))
        payload = json.dumps(data, indent=2) + "\n"
        (rdir / "baseline.json").write_text(payload, encoding="utf-8")
        (cfg.runs_dir / "last-baseline.json").write_text(payload, encoding="utf-8")
        path = cfg.runs_dir / f"phase2-{name}.json"
        path.write_text(payload, encoding="utf-8")
        log(f"capture[{name}]: {path.name} run={rel(rdir)}")
        return data, path, rdir

    def hwidctl(args: list[str], label: str, timeout: float = 120) -> tuple[Path, Any, str, str]:
        rdir, result, _ = lab.exec_logged("work", [GUEST_EXE, *args], timeout=timeout, label=label)
        out, err = result.text()
        log(f"{label}: rc={result.returncode} run={rel(rdir)}")
        for line in out.strip().splitlines():
            log(f"  {line}")
        for line in err.strip().splitlines():
            log(f"  stderr: {line}")
        return rdir, result, out, err

    def status(label: str) -> tuple[dict[str, Any], Path, str]:
        rdir, result, _ = lab.exec_logged("work", [GUEST_EXE, "status", "--json"], timeout=120, label=label)
        out, err = result.text()
        expect(result.ok, f"status[{label}] failed rc={result.returncode}: {(err or out).strip()}")
        data = json.loads(out)
        log(
            f"status[{label}]: journal={data['journal'].get('exists')} "
            f"machineGuid={data['registry'].get('machineGuid')} "
            f"vbr={data['volume'].get('vbrSerial')} win32Serial={data['volume'].get('win32Serial')} "
            f"gw={data.get('arp', {}).get('gateway')} gwMac={data.get('arp', {}).get('neighborMac')} "
            f"state={data.get('arp', {}).get('neighborState')} static={data.get('arp', {}).get('static')} "
            f"run={rel(rdir)}"
        )
        return data, rdir, rel(rdir)

    def reboot(label: str) -> str:
        t0 = time.monotonic()
        boot = lab.reboot_and_wait(cfg.work_vm, 300)
        elapsed = round(time.monotonic() - t0, 1)
        log(f"reboot[{label}]: new_boot={boot} elapsed_s={elapsed}")
        step(f"reboot-{label}", boot_time=boot, elapsed_s=elapsed)
        return boot

    def compare(label: str, before: dict[str, Any], after: dict[str, Any], expected_paths: list[str]) -> list[dict[str, Any]]:
        changes = change_list(before, after, volatile=False)
        got = sorted(c["path"] for c in changes)
        log(f"diff[{label}]: {describe(changes)}")
        expect(got == sorted(expected_paths), f"diff[{label}] paths {got} != expected {sorted(expected_paths)}")
        step(f"diff-{label}", changes=changes, expected_paths=sorted(expected_paths))
        return changes

    try:
        log("LAB-PHASE2 user-mode identifier series (registry, NTFS volume serial, ARP)")
        log(f"started_utc: {started_utc}")
        log(f"series_run: {rel(run_dir)}")

        # --- reset + baseline -------------------------------------------------
        reset1 = lab.reset_work()
        reset1_run = Path(reset1["run_dir"])
        log(f"reset[initial]: rc=ok test_signing_verified={reset1.get('test_signing_verified')} run={rel(reset1_run)}")
        step("reset-initial", run_dir=rel(reset1_run), summary=reset1)
        expect(reset1.get("test_signing_verified") is True, "initial reset did not verify test signing")

        h0, health0_run = health("before")
        expect(h0["secureBoot"]["value"] is False, f"SecureBoot not False: {h0['secureBoot']}")
        expect(h0["deviceGuard"]["value"]["vbsStatus"] == 0, f"VBS not 0: {h0['deviceGuard']}")
        log(
            f"health[before]: build={h0['os']['value']['build']}.{h0['os']['value']['revision']} "
            f"arch={h0['os']['value']['architecture']} secureBoot={h0['secureBoot']['value']} "
            f"vbsStatus={h0['deviceGuard']['value']['vbsStatus']} run={rel(health0_run)}"
        )

        before, before_path, before_run = capture("before")

        # --- build + selftest (fresh clone has no hwidctl.exe) ---------------
        push_run, push_res, _ = lab.push_file("work", ROOT / "lab" / "HwidCtl.cpp", r"C:\ProgramData\hwidlab\HwidCtl.cpp")
        expect(push_res.ok, "push of HwidCtl.cpp failed")
        build_run, build_res, _, _ = lab.run_ps_script(
            "work", ROOT / "lab" / "build-hwidctl.ps1", timeout=600, label="build-hwidctl"
        )
        build_out, build_err = build_res.text()
        expect(build_res.ok, f"build-hwidctl failed rc={build_res.returncode}: {(build_err or build_out)[-800:]}")
        pass_line = next((ln for ln in build_out.splitlines() if ln.startswith("PASS:")), "")
        summary_line = next((ln for ln in build_out.splitlines() if ln.startswith("SUMMARY:")), "")
        expect(bool(pass_line) and bool(summary_line), f"build output missing PASS/SUMMARY lines: {build_out[-500:]}")
        log(f"build+selftest: rc=0 run={rel(build_run)} {pass_line}")
        log(f"  {summary_line}")
        step("build-selftest", run_dir=rel(build_run), push_run=rel(push_run), pass_line=pass_line, summary=summary_line)

        st0, st0_run, st0_rel = status("status-before")
        expect(st0["journal"]["exists"] is False, "journal unexpectedly present in fresh clone")
        expect(st0["arp"].get("neighborFound") is True, f"gateway neighbor not found: {st0['arp']}")
        orig = {
            "systemUuid": before["computer"]["value"]["systemUuid"],
            "machineGuid": before["registry"]["value"]["machineGuid"],
            "hwProfileGuid": before["registry"]["value"]["hardwareProfileGuid"],
            "telemetryId": before["registry"]["value"]["telemetryMachineId"],
            "vbr64": before["volumeBootSectors"]["value"][0]["serial64"],
            "volSerial": before["volumes"]["value"][0]["serialNumber"],
            "gateway": st0["arp"]["gateway"],
            "gatewayMac": st0["arp"]["neighborMac"],
        }
        expect(orig["vbr64"][8:] == orig["volSerial"], "before baseline VBR low dword != Win32 volume serial")
        log(
            f"before: machineGuid={orig['machineGuid']} profile={orig['hwProfileGuid']} "
            f"telemetry={orig['telemetryId']} vbr=0x{orig['vbr64']} vol={orig['volSerial']} "
            f"gw={orig['gateway']} gwMac={orig['gatewayMac']} systemUuid={orig['systemUuid']}"
        )

        # --- cycle 1: apply -> reboot -> restore -> reboot --------------------
        apply1_run, apply1_res, apply1_out, _ = hwidctl(["apply", "--seed", SEED_CYCLE1], "apply-cycle1")
        expect(apply1_res.returncode == 0 and "apply ok" in apply1_out, "cycle1 apply failed")
        expect(f"seed: {SEED_CYCLE1}" in apply1_out, "cycle1 apply did not echo the seed")
        step("apply-cycle1", run_dir=rel(apply1_run), seed=SEED_CYCLE1)

        applied, applied_path, applied_run = capture("cycle1-applied")
        compare("cycle1-applied-pre-reboot", before, applied, PRE_REBOOT_CHANGED)
        volatile_pre = change_list(before, applied, volatile=True)
        volatile_pre_paths = sorted(c["path"] for c in volatile_pre)
        expect("arp.value[0].mac" in volatile_pre_paths, f"no ARP mac change pre-reboot: {volatile_pre_paths}")
        log(f"diff[cycle1-applied-volatile]: {describe(volatile_pre)}")
        applied_new_vbr = applied["volumeBootSectors"]["value"][0]["serial64"]
        new_registry = applied["registry"]["value"]
        expect(new_registry["machineGuid"] != orig["machineGuid"], "MachineGuid did not change")
        expect(new_registry["hardwareProfileGuid"] != orig["hwProfileGuid"], "HwProfileGuid did not change")
        expect(new_registry["telemetryMachineId"] != orig["telemetryId"], "SQM MachineId did not change")
        expect(applied_new_vbr != orig["vbr64"], "VBR serial did not change")

        st_applied, st_applied_run, st_applied_rel = status("status-cycle1-applied")
        expect(st_applied["journal"]["exists"] is True, "journal missing after apply")
        expect(st_applied["journal"]["records"] == EXPECTED_JOURNAL_RECORDS, f"journal records {st_applied['journal']}")
        expect(st_applied["journal"]["seed"] == SEED_CYCLE1, "journal seed mismatch")
        expect(st_applied["volume"]["win32Serial"] == orig["volSerial"], "mounted volume serial changed before reboot")
        expect(st_applied["volume"]["vbrSerial"] == applied_new_vbr, "status vbrSerial mismatch after apply")
        expect(st_applied["arp"].get("static") is True, "ARP neighbor not static/Permanent before reboot")
        spoof_mac = st_applied["arp"]["neighborMac"]
        expect(spoof_mac != orig["gatewayMac"], "ARP spoof equals real gateway MAC")
        step("status-cycle1-applied", run_dir=st_applied_rel, arp=st_applied["arp"], volume=st_applied["volume"])

        conflict_run, conflict_res, conflict_out, conflict_err = hwidctl(
            ["apply", "--seed", "should-conflict"], "apply-cycle1-conflict"
        )
        expect(conflict_res.returncode == 3, f"second apply exit code {conflict_res.returncode}, expected 3")
        expect("journal already exists" in (conflict_out + conflict_err), "conflict message missing")
        log(f"conflict check: second apply while journal present -> rc=3 run={rel(conflict_run)}")
        step("apply-conflict", run_dir=rel(conflict_run), returncode=conflict_res.returncode)

        reboot("cycle1")
        st_reboot, st_reboot_run, st_reboot_rel = status("status-cycle1-rebooted")
        expect(st_reboot["journal"]["exists"] is True, "journal did not survive reboot")
        expect(st_reboot["volume"]["win32Serial"] == applied_new_vbr[8:], "mounted volume serial did not update after reboot")
        expect(st_reboot["arp"].get("neighborFound") is True, "gateway neighbor missing after reboot")
        expect(st_reboot["arp"].get("static") is False, "ARP spoof unexpectedly persisted across reboot")
        expect(st_reboot["arp"]["neighborMac"] == orig["gatewayMac"], "gateway MAC not real after reboot")
        log(f"arp after reboot: old spoof {spoof_mac} cleared; gateway neighbor real {st_reboot['arp']['neighborMac']} ({st_reboot['arp']['neighborState']})")
        step("status-cycle1-rebooted", run_dir=st_reboot_rel, arp=st_reboot["arp"], volume=st_reboot["volume"])

        rebooted, rebooted_path, rebooted_run = capture("cycle1-rebooted")
        compare("cycle1-rebooted", before, rebooted, POST_REBOOT_CHANGED)
        expect(rebooted["volumes"]["value"][0]["serialNumber"] == applied_new_vbr[8:], "rebooted volume serial mismatch")
        expect(rebooted["volumeBootSectors"]["value"][0]["serial64"] == applied_new_vbr, "rebooted VBR serial mismatch")
        step("capture-cycle1-rebooted", run_dir=rel(rebooted_run))

        restore1_run, restore1_res, restore1_out, _ = hwidctl(["restore"], "restore-cycle1")
        expect(restore1_res.returncode == 0 and "restore ok: 5 record(s) undone" in restore1_out, "restore failed")
        step("restore-cycle1", run_dir=rel(restore1_run))

        restored_pre, restored_pre_path, restored_pre_run = capture("cycle1-restored")
        compare("cycle1-restored-pre-reboot", before, restored_pre, ["volumes.value[0].serialNumber"])
        log("  (VBR raw serial restored immediately; mounted volume serial stays cached until reboot)")

        reboot("cycle1-restore")
        restored, restored_path, restored_run = capture("cycle1-restored-rebooted")
        compare("cycle1-restored-rebooted", before, restored, [])
        volatile_after = change_list(before, restored, volatile=True)
        volatile_after_paths = sorted(c["path"] for c in volatile_after)
        expect(
            all(p == "utc" or p == "os.value.lastBootUTC" or p.startswith("arp") for p in volatile_after_paths),
            f"non-volatile difference after restore+reboot: {volatile_after_paths}",
        )
        log(f"diff[cycle1-restored-rebooted-volatile]: {describe(volatile_after)}")

        st_restored, st_restored_run, st_restored_rel = status("status-cycle1-restored")
        expect(st_restored["journal"]["exists"] is False, "journal still present after restore")
        expect(st_restored["registry"] == st0["registry"], "registry status differs from initial after restore")
        expect(st_restored["volume"] == st0["volume"], "volume status differs from initial after restore")
        expect(st_restored["arp"].get("neighborMac") == orig["gatewayMac"], "gateway MAC differs after restore")

        conn_run, conn_res, _ = lab.exec_logged(
            "work",
            ["powershell.exe", "-NoProfile", "-Command", "(Test-Connection 192.168.64.1 -Count 1 -Quiet)"],
            timeout=60,
            label="ping-gateway",
        )
        conn_out, _ = conn_res.text()
        expect(conn_res.ok and "True" in conn_out, f"gateway ping failed after restore: {conn_out!r}")
        log(f"connectivity after restore+reboot: gateway ping True run={rel(conn_run)}")
        step("cycle1-restored", restored_run=rel(restored_run), status_run=st_restored_rel, ping_run=rel(conn_run))

        # --- failure injection: rollback of registry + volume -----------------
        fail_cmd = f"set HWIDCTL_FAIL_AFTER=4&& {GUEST_EXE} apply --seed {SEED_FAIL}"
        fail_run, fail_res, _ = lab.exec_logged("work", ["cmd.exe", "/c", fail_cmd], timeout=120, label="apply-fail-after-4")
        fail_out, fail_err = fail_res.text()
        log(f"failure injection (HWIDCTL_FAIL_AFTER=4): rc={fail_res.returncode} run={rel(fail_run)}")
        for line in fail_out.strip().splitlines():
            log(f"  {line}")
        if fail_err.strip():
            for line in fail_err.strip().splitlines():
                log(f"  stderr: {line}")
        fail_combined = fail_out + "\n" + fail_err
        expect(fail_res.returncode == 1, f"failure injection exit code {fail_res.returncode}, expected 1")
        expect("injected failure after step 4" in fail_combined, "failure injection message missing")
        expect("rollback complete; journal removed" in fail_combined, "rollback did not complete")
        step("apply-fail-after-4", run_dir=rel(fail_run), returncode=fail_res.returncode)

        failroll, failroll_path, failroll_run = capture("fail4-rolled-back")
        compare("fail4-rolled-back", before, failroll, [])
        expect(failroll["volumeBootSectors"]["value"][0]["serial64"] == orig["vbr64"], "VBR not restored after rollback")
        st_fail, st_fail_run, st_fail_rel = status("status-fail4")
        expect(st_fail["journal"]["exists"] is False, "journal still present after rollback")
        expect(st_fail["registry"] == st0["registry"], "registry differs after rollback")
        expect(st_fail["volume"] == st0["volume"], "volume differs after rollback")
        expect(st_fail["arp"].get("neighborMac") == orig["gatewayMac"], "gateway MAC differs after rollback")
        step("fail4-status", run_dir=st_fail_rel)

        # --- cycle 2: apply -> reboot -> reset without restore ----------------
        apply2_run, apply2_res, apply2_out, _ = hwidctl(["apply", "--seed", SEED_CYCLE2], "apply-cycle2")
        expect(apply2_res.returncode == 0 and "apply ok" in apply2_out, "cycle2 apply failed")
        reboot("cycle2")
        cycle2, cycle2_path, cycle2_run = capture("cycle2-rebooted")
        compare("cycle2-rebooted", before, cycle2, POST_REBOOT_CHANGED)
        step("cycle2-rebooted", run_dir=rel(cycle2_run))

        reset2 = lab.reset_work()
        reset2_run = Path(reset2["run_dir"])
        log(f"reset[cycle2, without restore]: rc=ok test_signing_verified={reset2.get('test_signing_verified')} run={rel(reset2_run)}")
        expect(reset2.get("test_signing_verified") is True, "cycle2 reset did not verify test signing")
        step("reset-cycle2", run_dir=rel(reset2_run), summary=reset2)

        h2, health2_run = health("after-reset")
        expect(h2["secureBoot"]["value"] is False, f"SecureBoot not False after reset: {h2['secureBoot']}")
        expect(h2["deviceGuard"]["value"]["vbsStatus"] == 0, f"VBS not 0 after reset: {h2['deviceGuard']}")
        log(
            f"health[after-reset]: build={h2['os']['value']['build']}.{h2['os']['value']['revision']} "
            f"arch={h2['os']['value']['architecture']} secureBoot={h2['secureBoot']['value']} "
            f"vbsStatus={h2['deviceGuard']['value']['vbsStatus']} run={rel(health2_run)}"
        )

        after_reset, after_reset_path, after_reset_run = capture("cycle2-after-reset")
        reset_changes = compare("cycle2-after-reset", before, after_reset, ["computer.value.systemUuid"])
        expect(
            after_reset["computer"]["value"]["systemUuid"] != orig["systemUuid"],
            "clone System UUID did not change after reset",
        )
        log(
            f"after reset: journal/work-clone changes discarded; new clone SMBIOS System UUID "
            f"{orig['systemUuid']} -> {after_reset['computer']['value']['systemUuid']}"
        )

        journal_check_run, journal_res, _ = lab.exec_logged(
            "work",
            ["cmd.exe", "/c", f"if exist {GUEST_JOURNAL} (echo journal-present) else (echo journal-absent)"],
            timeout=60,
            label="check-journal-absent",
        )
        journal_out, _ = journal_res.text()
        expect(journal_res.ok and "journal-absent" in journal_out, f"journal file present after reset: {journal_out!r}")
        exe_check_run, exe_res, _ = lab.exec_logged(
            "work",
            ["cmd.exe", "/c", r"if exist C:\ProgramData\hwidlab\hwidctl.exe (echo exe-present) else (echo exe-absent)"],
            timeout=60,
            label="check-hwidctl-absent",
        )
        exe_out, _ = exe_res.text()
        expect(exe_res.ok and "exe-absent" in exe_out, f"hwidctl.exe unexpectedly present after reset: {exe_out!r}")
        log(f"post-reset marker check: journal file absent; work-clone binaries gone (expected fresh clone) run={rel(journal_check_run)}")
        step(
            "cycle2-after-reset",
            capture_run=rel(after_reset_run),
            reset_run=rel(reset2_run),
            health_run=rel(health2_run),
            system_uuid_before=orig["systemUuid"],
            system_uuid_after=after_reset["computer"]["value"]["systemUuid"],
            journal_check_run=rel(journal_check_run),
            exe_check_run=rel(exe_check_run),
        )

        verdict = "OK"
        log(
            "verdict: OK - registry (MachineGuid, Hardware Profile GUID, SQMClient MachineId), "
            "NTFS volume serial (after reboot) and per-boot ARP gateway entry are journaled, reversible, "
            "rollback-safe on injected failure, and fully discarded by vmctl reset (only the new clone's "
            "SMBIOS System UUID differs)"
        )
        return_code = 0
    except Exception as exc:  # noqa: BLE001 - record every failure in summary/meta
        error_text = f"{type(exc).__name__}: {exc}"
        traceback.print_exc()
        log(f"FAILED: {error_text}")
        verdict = "FAIL"
        return_code = 1
    finally:
        finished = utc_iso()
        elapsed = round(time.monotonic() - t_start, 1)
        log(f"finished_utc: {finished} elapsed_s={elapsed}")
        (run_dir / "summary.txt").write_text("\n".join(lines) + "\n", encoding="utf-8")
        meta = {
            "schema": 1,
            "kind": "lab-test",
            "label": "phase2-series",
            "vm": cfg.work_vm,
            "started_utc": started_utc,
            "finished_utc": finished,
            "elapsed_s": elapsed,
            "verdict": verdict,
            "error": error_text,
            "expected": {
                "pre_reboot_changed": PRE_REBOOT_CHANGED,
                "post_reboot_changed": POST_REBOOT_CHANGED,
                "journal_records": EXPECTED_JOURNAL_RECORDS,
            },
            "steps": steps,
            "series_run": rel(run_dir),
        }
        (run_dir / "meta.json").write_text(json.dumps(meta, indent=2) + "\n", encoding="utf-8")
        print(f"series run: {run_dir}", flush=True)
    return return_code


if __name__ == "__main__":
    raise SystemExit(main())
