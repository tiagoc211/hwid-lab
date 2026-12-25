#!/usr/bin/env python3
"""Phase 3 end-to-end series in the disposable work VM.

Runs from the repo root (``$LAB``) with the repo-local env:

    ./.conda/bin/python experiments/phase3_series.py

What it does (all inside ``HWID Lab Work``, never the base or source VM):

1. ``vmctl reset`` to a fresh work clone; health + read-only baseline capture.
2. Push ``lab/uefi/SmbiosUefi.c`` and compile it in-guest with MSVC for ARM64
   (the image staged on the ESP) and x64 (cross-build check).
3. Probe boot: stage the one-shot firmware boot entry with ``mode=probe``,
   reboot (the app writes its report + raw table to the ESP, then chainloads
   Windows), collect the artifacts, dump Windows' ``GetSystemFirmwareTable
   ('RSMB')`` view and compare it byte-for-byte with the UEFI raw table;
   inventory counts and the baseline must be unchanged.
4. Patch boot: stage ``mode=patch`` with a seed, reboot, collect; verify the
   report (applied=7, baseboard skipped), Windows' raw table == the rebuilt
   raw-after table, the baseline diff is exactly the 8 expected identifier
   paths with the Python-derived values, and counts are unchanged.
5. Normal reboot: the firmware restores its original SMBIOS table; Windows'
   raw dump, mssmbios``SMBiosData`` size and the baseline are back to the
   pre-patch values (zero diffs).
6. Recovery drill: stage ``mode=probe`` + ``chain=skip``. The app writes its
   report and returns to the firmware, which idles: the guest agent never
   answers. ``vmctl stop --vm work --kill`` + ``vmctl start --vm work`` boots
   Windows directly; the report shows chain=skip, the bootsequence entry was
   consumed, mssmbios sees the original table and the baseline is unchanged.
7. ``vmctl reset`` without any restore: health/capture; the new clone differs
   from the first one only in ``computer.value.systemUuid``; the custom
   firmware boot entry and the ESP files are gone.

Writes ``runs/<stamp>-phase3-series/summary.txt`` and ``meta.json``; pulled
report/raw/config artifacts and baseline snapshots are stored inside that run
directory. Exits nonzero if any expectation fails.
"""

from __future__ import annotations

import hashlib
import json
import re
import sys
import time
import traceback
import uuid
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "src"))

from hwid_lab.baseline import diff_baselines  # noqa: E402
from hwid_lab.lab import AGENT_MARKER, Lab, load_config, new_run_dir, utc_iso  # noqa: E402

UEFI_DIR = ROOT / "lab" / "uefi"
GUEST_UEFI = r"C:\ProgramData\hwidlab\uefi"
GUEST_OUT = GUEST_UEFI + r"\out"
GUEST_INVENTORY = r"C:\ProgramData\hwidlab\inventory.exe"

SEED = "phase3-series-vm"

CROCKFORD = "0123456789ABCDEFGHJKMNPQRSTVWXYZ"
EXPECTED_COUNTS = {"system": 1, "board": 0, "chassis": 1, "memoryDevice": 1}
ORIG_RAW_LEN = 376  # QEMU/OVMF SMBIOS 3.0 table, 9 structures, 0x178 bytes
PATCHED_RAW_LEN = 457  # same table after adding the SKU/family/serial strings (0x1C9)

PATCHED_CHANGED = sorted(
    [
        "chassis.value.serialNumber",
        "computer.value.biosSerial",
        "computer.value.identifyingNumber",
        "computer.value.systemFamily",
        "computer.value.systemSkuNumber",
        "computer.value.systemUuid",
        "memoryModules.value[0].partNumber",
        "memoryModules.value[0].serialNumber",
    ]
)

# Originals on a fresh QEMU/OVMF work clone (see runs/phase3/baseline-after-revert.json).
ORIGINAL_BASELINE_VALUES = {
    "computer.value.systemFamily": None,
    "computer.value.identifyingNumber": "",
    "computer.value.skuNumber": None,
    "computer.value.systemSkuNumber": None,
    "computer.value.biosSerial": None,
    "chassis.value.serialNumber": "",
    "memoryModules.value[0].partNumber": None,
    "memoryModules.value[0].serialNumber": None,
}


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


def derive_hash(seed: str, domain: str) -> bytes:
    return hashlib.sha256(("hwidlab/smbios/v1/" + domain + ":" + seed).encode("utf-8")).digest()


def derive_token(seed: str, domain: str, n: int, prefix: str = "") -> str:
    h = derive_hash(seed, domain)
    return prefix + "".join(CROCKFORD[h[i] & 31] for i in range(n))


def derive_uuid(seed: str, domain: str) -> tuple[str, bytes]:
    h = bytearray(derive_hash(seed, domain))
    h[6] = (h[6] & 0x0F) | 0x40
    h[8] = (h[8] & 0x3F) | 0x80
    raw = bytes([h[3], h[2], h[1], h[0], h[5], h[4], h[7], h[6]]) + bytes(h[8:16])
    return str(uuid.UUID(bytes_le=raw)).upper(), raw


def derive_expected(seed: str) -> dict[str, str]:
    """Mirror SmbiosUefi.c's hwidlab/smbios/v1 derivation in Python."""
    sys_uuid, _ = derive_uuid(seed, "system-uuid")
    return {
        "uuid": sys_uuid,
        "system_serial": derive_token(seed, "system-serial", 12),
        "system_sku": derive_token(seed, "system-sku", 8, "HLAB-"),
        "system_family": derive_token(seed, "system-family", 8, "HLAB-"),
        "baseboard_serial": derive_token(seed, "baseboard-serial", 12),
        "chassis_serial": derive_token(seed, "chassis-serial", 12),
        "memory_serial": derive_token(seed, "memory-serial:0", 12),
        "memory_part": derive_token(seed, "memory-part:0", 8, "HLAB-"),
    }


def expected_patched_values(exp: dict[str, str]) -> dict[str, str]:
    return {
        "chassis.value.serialNumber": exp["chassis_serial"],
        "computer.value.biosSerial": exp["system_serial"],
        "computer.value.identifyingNumber": exp["system_serial"],
        "computer.value.systemFamily": exp["system_family"],
        "computer.value.systemSkuNumber": exp["system_sku"],
        "computer.value.systemUuid": exp["uuid"],
        "memoryModules.value[0].partNumber": exp["memory_part"],
        "memoryModules.value[0].serialNumber": exp["memory_serial"],
    }


def change_list(before: dict[str, Any], after: dict[str, Any]) -> list[dict[str, Any]]:
    return diff_baselines(before, after, include_volatile=False)


def describe(changes: list[dict[str, Any]]) -> str:
    if not changes:
        return "none"
    return "; ".join(f"{c['path']}: {c['before']} -> {c['after']}" for c in changes)


def baseline_value(baseline: dict[str, Any], path: str) -> Any:
    """Read a dotted baseline path such as memoryModules.value[0].partNumber."""
    node: Any = baseline
    for part in path.split("."):
        m = re.fullmatch(r"([A-Za-z0-9_]+)(?:\[(\d+)\])?", part)
        expect(m is not None, f"bad baseline path part: {part!r}")
        node = node[m.group(1)]
        if m.group(2) is not None:
            node = node[int(m.group(2))]
    return node


def split_windows_dump(data: bytes, tag: str) -> tuple[bytes, dict[str, int]]:
    """Split RawSMBIOSData (8-byte header + table) and check its framing."""
    expect(len(data) >= 8, f"windows raw dump[{tag}] too short: {len(data)} bytes")
    length = int.from_bytes(data[4:8], "little")
    expect(length == len(data) - 8, f"windows raw dump[{tag}] header length {length} != payload {len(data) - 8}")
    header = {
        "used20CallingMethod": data[0],
        "major": data[1],
        "minor": data[2],
        "dmiRevision": data[3],
        "length": length,
    }
    return data[8:], header


def main() -> int:
    cfg = load_config()
    lab = Lab(cfg)
    started_utc = utc_iso()
    t_start = time.monotonic()
    run_dir = new_run_dir(cfg.runs_dir, "phase3-series")
    artifacts = run_dir / "artifacts"
    baselines = run_dir / "baselines"
    lines: list[str] = []
    steps: list[dict[str, Any]] = []
    verdict = "FAIL"
    error_text: str | None = None

    exp = derive_expected(SEED)
    expected_patched = expected_patched_values(exp)
    _, seed_uuid_raw = derive_uuid(SEED, "system-uuid")

    def log(text: str) -> None:
        print(text, flush=True)
        lines.append(text)

    def step(name: str, **info: Any) -> None:
        steps.append({"step": name, **info})

    # -- host helpers -------------------------------------------------------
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
        baselines.mkdir(parents=True, exist_ok=True)
        path = baselines / f"{name}.json"
        path.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")
        log(f"capture[{name}]: {rel(path)} run={rel(rdir)}")
        return data, path, rdir

    def run_ps(label: str, script: Path, extra: list[str] | None = None, timeout: float = 120) -> tuple[Path, str, str]:
        rdir, result, _, _ = lab.run_ps_script("work", script, extra_args=extra, timeout=timeout, label=label)
        out, err = result.text()
        expect(result.ok, f"{label} failed rc={result.returncode}: {(err or out).strip()[-800:]}")
        log(f"{label}: rc=0 run={rel(rdir)}")
        return rdir, out, err

    def pull(guest_path: str, local_path: Path, label: str) -> Path:
        local_path.parent.mkdir(parents=True, exist_ok=True)
        rdir, result, _ = lab.pull_file("work", guest_path, local_path, label=label)
        out, err = result.text()
        expect(result.ok and local_path.exists(), f"{label}: pull of {guest_path} failed rc={result.returncode}: {(err or out).strip()[:200]}")
        log(f"{label}: {rel(local_path)} ({local_path.stat().st_size} bytes) run={rel(rdir)}")
        return rdir

    def reboot(label: str) -> str:
        t0 = time.monotonic()
        boot = lab.reboot_and_wait(cfg.work_vm, 300)
        elapsed = round(time.monotonic() - t0, 1)
        log(f"reboot[{label}]: new_boot={boot} elapsed_s={elapsed}")
        step(f"reboot-{label}", boot_time=boot, elapsed_s=elapsed)
        return boot

    def counts(label: str) -> tuple[dict[str, Any], Path]:
        rdir, result, _ = lab.exec_logged("work", [GUEST_INVENTORY, "--counts"], timeout=60, label=label)
        out, err = result.text()
        expect(result.ok, f"inventory --counts[{label}] failed rc={result.returncode}: {(err or out).strip()[:300]}")
        line = next((ln.strip() for ln in out.splitlines() if ln.strip().startswith("{")), "")
        expect(bool(line), f"inventory --counts[{label}] no JSON line: {out[-300:]!r}")
        data = json.loads(line)
        expect(data.get("source") == "windows", f"counts[{label}] source: {data}")
        expect(data.get("counts") == EXPECTED_COUNTS, f"counts[{label}] counts {data.get('counts')} != {EXPECTED_COUNTS}")
        expect(data.get("endMarker") is True and data.get("trailingBytes") == 0, f"counts[{label}] framing: {data}")
        log(f"counts[{label}]: {json.dumps(data, separators=(',', ':'))} run={rel(rdir)}")
        return data, rdir

    def mssmbios_len(label: str) -> tuple[int, Path]:
        ps = (
            "$p = Get-ItemProperty 'HKLM:\\SYSTEM\\CurrentControlSet\\Services\\mssmbios\\Data' -ErrorAction SilentlyContinue; "
            "if ($p -and $null -ne $p.SMBiosData) { 'smbiosdata=' + $p.SMBiosData.Length } else { 'smbiosdata=missing' }"
        )
        rdir, result, _ = lab.exec_logged("work", ["powershell.exe", "-NoProfile", "-Command", ps], timeout=60, label=label)
        out, err = result.text()
        m = re.search(r"smbiosdata=(\d+|missing)", out)
        expect(result.ok and m is not None, f"{label}: unexpected output: {(out + err).strip()[:200]!r}")
        expect(m.group(1) != "missing", f"{label}: mssmbios SMBiosData value is missing")
        n = int(m.group(1))
        log(f"{label}: mssmbios SMBiosData={n} bytes run={rel(rdir)}")
        return n, rdir

    def stage(label: str, mode: str, extra: list[str] | None = None) -> tuple[Path, str]:
        args = ["-Mode", mode, "-Seed", SEED, *(extra or [])]
        rdir, out, _ = run_ps(f"stage-smbios-{label}", UEFI_DIR / "stage-smbios.ps1", args, timeout=90)
        expect(f"config: mode={mode} | seed={SEED}" in out, f"stage[{label}] config line missing: {out[-400:]!r}")
        expect("entry: {" in out, f"stage[{label}] entry line missing: {out[-400:]!r}")
        expect("bootsequence" in out, f"stage[{label}] bootsequence not set: {out[-400:]!r}")
        cfg_line = next((ln for ln in out.splitlines() if ln.startswith("config:")), "")
        log(f"stage[{label}]: {cfg_line} (entry + bootsequence set) run={rel(rdir)}")
        return rdir, out

    def collect(tag: str) -> tuple[Path, bool, Path]:
        adir = artifacts / tag
        adir.mkdir(parents=True, exist_ok=True)
        rdir, out, _ = run_ps(f"collect-smbios-{tag}", UEFI_DIR / "collect-smbios.ps1", timeout=90)
        expect("--- smbios-report.txt ---" in out, f"collect[{tag}]: report missing on ESP: {out[-400:]!r}")
        expect("--- smbios-chainload-failed.txt MISSING ---" in out, f"collect[{tag}]: chainload failure marker present")
        for name in ("smbios-report.txt", "smbios-config.txt", "smbios-raw-before.bin"):
            pull(GUEST_OUT + "\\" + name, adir / name, f"pull-{tag}-{name}")
        has_after = "smbios-raw-after.bin:" in out
        if has_after:
            pull(GUEST_OUT + r"\smbios-raw-after.bin", adir / "smbios-raw-after.bin", f"pull-{tag}-smbios-raw-after.bin")
        return adir, has_after, rdir

    def read_report(adir: Path) -> str:
        text = (adir / "smbios-report.txt").read_text(encoding="utf-8", errors="replace")
        return text.replace("\r\n", "\n")

    def windows_dump(tag: str) -> tuple[bytes, Path]:
        adir = artifacts / tag
        adir.mkdir(parents=True, exist_ok=True)
        rdir, out, _ = run_ps(f"dump-windows-smbios-{tag}", UEFI_DIR / "dump-windows-smbios.ps1", timeout=90)
        m = re.search(r"size=(\d+)\s+got=(\d+)", out)
        expect(m is not None and m.group(1) == m.group(2), f"dump-windows-smbios[{tag}] unexpected output: {out[-300:]!r}")
        size = int(m.group(1))
        local = adir / "windows-smbios-raw.bin"
        pull(GUEST_OUT + r"\windows-smbios-raw.bin", local, f"pull-{tag}-windows-smbios-raw.bin")
        data = local.read_bytes()
        expect(len(data) == size, f"dump[{tag}] size {len(data)} != reported {size}")
        return data, rdir

    def compare_paths(label: str, before: dict[str, Any], after: dict[str, Any], expected_paths: list[str]) -> list[dict[str, Any]]:
        changes = change_list(before, after)
        got = sorted(c["path"] for c in changes)
        log(f"diff[{label}]: {describe(changes)}")
        expect(got == sorted(expected_paths), f"diff[{label}] paths {got} != expected {sorted(expected_paths)}")
        step(f"diff-{label}", changes=changes, expected_paths=sorted(expected_paths))
        return changes

    try:
        log("LAB-PHASE3 UEFI/SMBIOS series (probe, patch, revert, recovery drill, reset)")
        log(f"started_utc: {started_utc}")
        log(f"series_run: {rel(run_dir)}")

        # Python mirror self-check against manual phase3-lab07-vm evidence.
        manual = derive_expected("phase3-lab07-vm")
        expect(
            manual["uuid"] == "72C159BF-5D1D-40D4-A3F5-B9C3EBB127CB"
            and manual["system_serial"] == "SV0Y9BJJGGQQ"
            and manual["system_sku"] == "HLAB-D75S69GB"
            and manual["system_family"] == "HLAB-4JXYF7MQ"
            and manual["chassis_serial"] == "PBNG4S68WJXT"
            and manual["memory_serial"] == "JE9NF0TYQP83"
            and manual["memory_part"] == "HLAB-MY7ER5NP"
            and manual["baseboard_serial"] == "AAW9SE6XEWHA",
            f"Python derivation mirror does not match manual evidence: {manual}",
        )
        log(f"seed: {SEED}")
        for key, val in exp.items():
            log(f"  derived {key}: {val}")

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
        step("health-before", run_dir=rel(health0_run))

        before, before_path, before_run = capture("before")
        orig_uuid = str(before["computer"]["value"]["systemUuid"]).upper()
        expect(
            re.fullmatch(r"[0-9A-F]{8}-[0-9A-F]{4}-[0-9A-F]{4}-[0-9A-F]{4}-[0-9A-F]{12}", str(orig_uuid)) is not None,
            f"before baseline System UUID not a canonical UUID: {orig_uuid!r}",
        )
        expect(before["chassis"].get("status") == "observed", f"before baseline has no chassis probe: {before.get('chassis')}")
        expect(len(before["memoryModules"]["value"]) == 1, f"expected one memory device, got {len(before['memoryModules']['value'])}")
        for path, expected in ORIGINAL_BASELINE_VALUES.items():
            actual = baseline_value(before, path)
            expect(actual == expected, f"before baseline {path} = {actual!r}, expected {expected!r}")
        log(
            f"before: uuid={orig_uuid} family={before['computer']['value']['systemFamily']!r} "
            f"sku={before['computer']['value']['systemSkuNumber']!r} chassisSku="
            f"{before['chassis']['value']['smbiosAssetTag']!r} chassisSerial={before['chassis']['value']['serialNumber']!r} "
            f"dimm={before['memoryModules']['value'][0]['deviceLocator']!r}"
        )
        step("capture-before", baseline=rel(before_path), run_dir=rel(before_run), system_uuid=orig_uuid)

        # --- push + build (ARM64 image, x64 cross-build) ----------------------
        push_run, push_res, _ = lab.push_file("work", UEFI_DIR / "SmbiosUefi.c", GUEST_UEFI + r"\smbios.c", label="push-smbios-source")
        expect(push_res.ok, "push of lab/uefi/SmbiosUefi.c failed")
        log(f"push: lab/uefi/SmbiosUefi.c -> {GUEST_UEFI}\\smbios.c run={rel(push_run)}")

        build1_run, build1_out, _ = run_ps("build-smbios-arm64", UEFI_DIR / "build-smbios.ps1", timeout=300)
        m = re.search(r"built (.+?) \((\d+) bytes\)", build1_out)
        expect(m is not None and m.group(1).lower().endswith("smbios.efi"), f"ARM64 build output unparsed: {build1_out[-400:]!r}")
        arm64_bytes = int(m.group(2))
        expect(arm64_bytes > 0, "ARM64 smbios.efi is empty")
        log(f"build[arm64]: {m.group(1)} ({arm64_bytes} bytes)")

        build2_run, build2_out, _ = run_ps(
            "build-smbios-x64",
            UEFI_DIR / "build-smbios.ps1",
            ["-Arch", "x64", "-Out", GUEST_UEFI + r"\smbios-x64.efi"],
            timeout=300,
        )
        m = re.search(r"built (.+?) \((\d+) bytes\)", build2_out)
        expect(m is not None and m.group(1).lower().endswith("smbios-x64.efi"), f"x64 build output unparsed: {build2_out[-400:]!r}")
        x64_bytes = int(m.group(2))
        expect(x64_bytes > 0, "x64 smbios-x64.efi is empty")
        log(f"build[x64]: {m.group(1)} ({x64_bytes} bytes)")
        step(
            "build-smbios",
            push_run=rel(push_run),
            arm64_run=rel(build1_run),
            arm64_bytes=arm64_bytes,
            x64_run=rel(build2_run),
            x64_bytes=x64_bytes,
        )

        # --- probe boot -------------------------------------------------------
        stage_run, _ = stage("probe", "probe")
        reboot("probe")
        counts_probe, counts_probe_run = counts("counts-probe")
        adir_probe, has_after_probe, collect_probe_run = collect("probe")
        expect(not has_after_probe, "probe boot unexpectedly wrote smbios-raw-after.bin")
        report_probe = read_report(adir_probe)
        for needle in (
            "hwidlab smbios uefi app v1",
            "open_root rc=0",
            "mode=probe (probe)",
            f"seed={SEED}",
            "fields=0x0F",
            "chain=windows",
            "config_file=found",
            "sha256_selftest=ok",
            "selected_source=smbios3",
            "parse rc=0",
            "table_before total=9 end=0x0178",
            "table_before_inventory: system=1 board=0 chassis=1 memoryDevice=1",
            "write smbios-raw-before.bin rc=0",
            "result=OK (probe only)",
            "chainload: calling LoadImage/StartImage bootmgfw.efi",
            "chainload failed",
        ):
            if needle == "chainload failed":
                expect(needle not in report_probe, "probe report contains a chainload failure")
            else:
                expect(needle in report_probe, f"probe report missing {needle!r}:\n{report_probe}")
        raw_probe = (adir_probe / "smbios-raw-before.bin").read_bytes()
        expect(len(raw_probe) == ORIG_RAW_LEN, f"probe raw-before is {len(raw_probe)} bytes, expected {ORIG_RAW_LEN}")
        dump_probe, dump_probe_run = windows_dump("probe")
        orig_dump = dump_probe
        orig_raw, hdr_probe = split_windows_dump(dump_probe, "probe")
        expect(hdr_probe["major"] == 3 and hdr_probe["minor"] == 0, f"Windows raw SMBIOS version unexpected: {hdr_probe}")
        expect(len(dump_probe) == ORIG_RAW_LEN + 8, f"probe Windows raw dump is {len(dump_probe)} bytes, expected {ORIG_RAW_LEN + 8}")
        expect(orig_raw == raw_probe, "Windows probe raw SMBIOS table != UEFI raw-before table")
        mlen_probe, mssmbios_probe_run = mssmbios_len("mssmbios-probe")
        expect(mlen_probe == len(dump_probe), f"probe mssmbios SMBiosData {mlen_probe} != Windows raw dump {len(dump_probe)}")
        probe_base, probe_base_path, probe_base_run = capture("probe-booted")
        compare_paths("probe-booted", before, probe_base, [])
        log(
            f"probe: report OK, raw-before {len(raw_probe)} B == Windows raw table, mssmbios={mlen_probe} B, "
            f"dump header={hdr_probe}"
        )
        step(
            "probe-boot",
            stage_run=rel(stage_run),
            counts_run=rel(counts_probe_run),
            collect_run=rel(collect_probe_run),
            report=rel(adir_probe / "smbios-report.txt"),
            raw_before=rel(adir_probe / "smbios-raw-before.bin"),
            windows_dump_run=rel(dump_probe_run),
            mssmbios_run=rel(mssmbios_probe_run),
            capture_run=rel(probe_base_run),
            raw_bytes=len(raw_probe),
            header=hdr_probe,
        )

        # --- patch boot -------------------------------------------------------
        stage_run, _ = stage("patch", "patch")
        reboot("patch")
        counts_patch, counts_patch_run = counts("counts-patch")
        adir_patch, has_after_patch, collect_patch_run = collect("patch")
        expect(has_after_patch, "patch boot did not write smbios-raw-after.bin")
        report_patch = read_report(adir_patch)
        for needle in (
            "mode=patch (patch)",
            f"seed={SEED}",
            "fields=0x0F",
            "chain=windows",
            "config_file=found",
            "sha256_selftest=ok",
            "selected_source=smbios3",
            "parse rc=0",
            "table_before total=9 end=0x0178",
            "patch_summary: dimms=1 applied=7 skipped=1",
            "patch type=2 (baseboard): no structure in this firmware table, skipped",
            "low4g=1 memtype=runtime",
            "write smbios-raw-after.bin rc=0",
            "install SMBIOS3_TABLE_GUID rc=0x0000000000000000",
            "install SMBIOS_TABLE_GUID skipped (no SMBIOS 2.x entry point)",
            "result=OK (patched table installed)",
            "chainload: calling LoadImage/StartImage bootmgfw.efi",
        ):
            expect(needle in report_patch, f"patch report missing {needle!r}:\n{report_patch}")
        expect("chainload failed" not in report_patch, "patch report contains a chainload failure")
        expect(f"rebuilt: size=0x{PATCHED_RAW_LEN:04X} old_size=0x{ORIG_RAW_LEN:04X}" in report_patch, "patch report rebuilt sizes unexpected")
        expect(f"system-uuid: {orig_uuid} -> {exp['uuid']}" in report_patch, "patch report UUID transition missing")
        for needle in (
            f'system-serial: (none) -> "{exp["system_serial"]}"',
            f'system-sku: (none) -> "{exp["system_sku"]}"',
            f'system-family: (none) -> "{exp["system_family"]}"',
            f'chassis-serial: (none) -> "{exp["chassis_serial"]}"',
            f'memory-serial: (none) -> "{exp["memory_serial"]}"',
            f'memory-part: (none) -> "{exp["memory_part"]}"',
        ):
            expect(needle in report_patch, f"patch report missing patch line {needle!r}")

        raw_before_patch = (adir_patch / "smbios-raw-before.bin").read_bytes()
        raw_after_patch = (adir_patch / "smbios-raw-after.bin").read_bytes()
        expect(raw_before_patch == orig_raw, "patch-boot raw-before differs from the original firmware table")
        expect(len(raw_after_patch) == PATCHED_RAW_LEN, f"raw-after is {len(raw_after_patch)} bytes, expected {PATCHED_RAW_LEN}")
        # Derived identifiers must be present in the rebuilt table; the skipped
        # baseboard serial must not be.
        for key in ("system_serial", "system_sku", "system_family", "chassis_serial", "memory_serial", "memory_part"):
            token = exp[key].encode("ascii") + b"\0"
            expect(token in raw_after_patch, f"raw-after does not contain derived {key} {exp[key]!r}")
        expect(seed_uuid_raw in raw_after_patch, "raw-after does not contain the derived Type 1 UUID bytes")
        expect(exp["baseboard_serial"].encode("ascii") + b"\0" not in raw_after_patch, "raw-after contains the skipped baseboard serial")

        dump_patch, dump_patch_run = windows_dump("patch")
        patched_raw, hdr_patch = split_windows_dump(dump_patch, "patch")
        expect(len(dump_patch) == PATCHED_RAW_LEN + 8, f"patch Windows raw dump is {len(dump_patch)} bytes, expected {PATCHED_RAW_LEN + 8}")
        expect(hdr_patch["major"] == 3 and hdr_patch["minor"] == 0, f"patch Windows raw SMBIOS version unexpected: {hdr_patch}")
        expect(patched_raw == raw_after_patch, "Windows patch raw SMBIOS table != UEFI raw-after table")
        mlen_patch, mssmbios_patch_run = mssmbios_len("mssmbios-patch")
        expect(mlen_patch == len(dump_patch), f"patch mssmbios SMBiosData {mlen_patch} != Windows raw dump {len(dump_patch)}")

        patched, patched_path, patched_run = capture("patched")
        changes_patch = change_list(before, patched)
        log(f"diff[patched]: {describe(changes_patch)}")
        got_map = {c["path"]: (c["kind"], c["after"]) for c in changes_patch}
        expect(
            sorted(got_map) == PATCHED_CHANGED,
            f"diff[patched] paths {sorted(got_map)} != expected {PATCHED_CHANGED}",
        )
        for path, want in expected_patched.items():
            kind, got = got_map[path]
            expect(kind == "changed", f"diff[patched] {path} kind {kind!r}, expected changed")
            if path == "computer.value.systemUuid":
                expect(str(got).upper() == want.upper(), f"diff[patched] {path} = {got!r}, expected derived {want!r}")
            else:
                expect(got == want, f"diff[patched] {path} = {got!r}, expected derived {want!r}")
        step(
            "diff-patched",
            changes=changes_patch,
            expected={path: expected_patched[path] for path in PATCHED_CHANGED},
            baseline=rel(patched_path),
            run_dir=rel(patched_run),
        )
        log(
            f"patch: report OK (applied=7 skipped=1), raw-after {len(raw_after_patch)} B == Windows raw table, "
            f"mssmbios={mlen_patch} B, {len(changes_patch)} baseline paths changed with derived values"
        )
        step(
            "patch-boot",
            stage_run=rel(stage_run),
            counts_run=rel(counts_patch_run),
            collect_run=rel(collect_patch_run),
            report=rel(adir_patch / "smbios-report.txt"),
            raw_before=rel(adir_patch / "smbios-raw-before.bin"),
            raw_after=rel(adir_patch / "smbios-raw-after.bin"),
            windows_dump_run=rel(dump_patch_run),
            mssmbios_run=rel(mssmbios_patch_run),
            header=hdr_patch,
        )

        # --- normal reboot restores the original SMBIOS ------------------------
        reboot("revert")
        counts_revert, counts_revert_run = counts("counts-revert")
        dump_revert, dump_revert_run = windows_dump("revert")
        expect(dump_revert == orig_dump, "normal reboot did not restore the original Windows SMBIOS table bytes")
        mlen_revert, mssmbios_revert_run = mssmbios_len("mssmbios-revert")
        expect(mlen_revert == len(orig_dump), f"revert mssmbios SMBiosData {mlen_revert} != original {len(orig_dump)}")
        reverted, reverted_path, reverted_run = capture("reverted")
        compare_paths("reverted", before, reverted, [])
        expect(str(reverted["computer"]["value"]["systemUuid"]).upper() == orig_uuid, "reverted System UUID differs from original")
        log("revert: normal reboot restored the original SMBIOS table (bytes, mssmbios size, baseline zero diffs)")
        step(
            "revert-boot",
            counts_run=rel(counts_revert_run),
            windows_dump_run=rel(dump_revert_run),
            mssmbios_run=rel(mssmbios_revert_run),
            capture_run=rel(reverted_run),
            baseline=rel(reverted_path),
        )

        # --- recovery drill: chain=skip -> firmware idles -> kill + start ------
        stage_run, _ = stage("drill", "probe", ["-Chain", "skip"])
        sh_run, sh_res, _ = lab.exec_logged("work", ["cmd.exe", "/c", "shutdown /r /t 0 /f"], timeout=20, label="drill-shutdown")
        log(f"drill: reboot requested with chain=skip staged rc={sh_res.returncode} run={rel(sh_run)}")
        time.sleep(16)
        drill_polls: list[dict[str, Any]] = []
        for i in range(1, 7):
            rdir, result, _ = lab.exec_logged("work", ["cmd.exe", "/c", "echo", AGENT_MARKER], timeout=8, label=f"drill-poll-{i}")
            out, err = result.text()
            answered = result.ok and AGENT_MARKER in out
            detail = (out.strip() or err.strip() or f"rc={result.returncode}").replace("\n", " ")[:120]
            drill_polls.append({"poll": i, "answered": answered, "detail": detail, "run_dir": rel(rdir)})
            log(f"drill poll {i}/6: agent_answered={answered} detail={detail!r} run={rel(rdir)}")
            expect(not answered, f"guest agent answered during chain=skip idle (poll {i})")
            if i < 6:
                time.sleep(6)
        vm_status = lab.utm.status(cfg.work_vm)
        expect(vm_status == "started", f"VM status during chain=skip idle is {vm_status!r}, expected 'started' (firmware idling)")
        log(f"drill: 6/6 agent polls unanswered, VM status={vm_status} (app returned, firmware idling)")

        stop_summary = lab.stop_vm("work", mode="kill")
        log(f"drill: vmctl stop --vm work --kill -> {stop_summary}")
        expect(stop_summary.get("status") == "stopped", f"stop --kill did not stop the VM: {stop_summary}")
        start_summary = lab.start_vm("work", timeout=300)
        log(f"drill: vmctl start --vm work -> {start_summary}")
        expect(start_summary.get("status") == "started" and not start_summary.get("already_running"), f"start failed: {start_summary}")
        expect(start_summary.get("agent_wait_s") is not None, f"agent never became ready after restart: {start_summary}")
        counts_drill, counts_drill_run = counts("counts-drill")

        adir_drill, has_after_drill, collect_drill_run = collect("drill")
        expect(not has_after_drill, "chain=skip drill unexpectedly wrote smbios-raw-after.bin")
        report_drill = read_report(adir_drill)
        for needle in (
            "mode=probe (probe)",
            f"seed={SEED}",
            "fields=0x0F",
            "chain=skip",
            "config_file=found",
            "sha256_selftest=ok",
            "selected_source=smbios3",
            "parse rc=0",
            "table_before total=9 end=0x0178",
            "result=OK (probe only)",
            "chainload: skipped by config (returning to firmware)",
        ):
            expect(needle in report_drill, f"drill report missing {needle!r}:\n{report_drill}")
        expect("chain=windows" not in report_drill and "calling LoadImage" not in report_drill, "drill report shows a chainload")
        cfg_drill = (adir_drill / "smbios-config.txt").read_text(encoding="ascii", errors="replace").replace("\r\n", "\n")
        expect("chain=skip" in cfg_drill, f"drill config missing chain=skip: {cfg_drill!r}")
        raw_before_drill = (adir_drill / "smbios-raw-before.bin").read_bytes()
        expect(raw_before_drill == orig_raw, "drill raw-before differs from the original firmware table")

        fw_run, fw_res, _ = lab.exec_logged("work", ["bcdedit.exe", "/enum", "{fwbootmgr}"], timeout=60, label="drill-fwbootmgr")
        fw_out, fw_err = fw_res.text()
        expect(fw_res.ok, f"bcdedit /enum {{fwbootmgr}} failed rc={fw_res.returncode}: {(fw_err or fw_out).strip()[:200]}")
        expect("bootsequence" not in fw_out, f"bootsequence still present after the chain=skip boot: {fw_out!r}")
        log("drill: bcdedit /enum {fwbootmgr} -> bootsequence consumed; one-shot entry cleared")

        dump_drill, dump_drill_run = windows_dump("drill")
        expect(dump_drill == orig_dump, "drill recovery boot: Windows raw SMBIOS table differs from the original")
        mlen_drill, mssmbios_drill_run = mssmbios_len("mssmbios-drill")
        expect(mlen_drill == len(orig_dump), f"drill mssmbios SMBiosData {mlen_drill} != original {len(orig_dump)}")
        drill_base, drill_base_path, drill_base_run = capture("drill-after-recovery")
        compare_paths("drill-after-recovery", before, drill_base, [])
        log("drill: Windows booted via stop --kill + start (no reset), original SMBIOS visible, baseline zero diffs")
        step(
            "recovery-drill",
            stage_run=rel(stage_run),
            shutdown_run=rel(sh_run),
            polls=drill_polls,
            vm_status_during_idle=vm_status,
            stop=stop_summary,
            start=start_summary,
            counts_run=rel(counts_drill_run),
            collect_run=rel(collect_drill_run),
            report=rel(adir_drill / "smbios-report.txt"),
            fwbootmgr_run=rel(fw_run),
            windows_dump_run=rel(dump_drill_run),
            mssmbios_run=rel(mssmbios_drill_run),
            capture_run=rel(drill_base_run),
            baseline=rel(drill_base_path),
        )

        # --- final reset: fresh clone discards everything ----------------------
        reset2 = lab.reset_work()
        reset2_run = Path(reset2["run_dir"])
        log(f"reset[final, no restore]: rc=ok test_signing_verified={reset2.get('test_signing_verified')} run={rel(reset2_run)}")
        expect(reset2.get("test_signing_verified") is True, "final reset did not verify test signing")
        step("reset-final", run_dir=rel(reset2_run), summary=reset2)

        h2, health2_run = health("after-reset")
        expect(h2["secureBoot"]["value"] is False, f"SecureBoot not False after reset: {h2['secureBoot']}")
        expect(h2["deviceGuard"]["value"]["vbsStatus"] == 0, f"VBS not 0 after reset: {h2['deviceGuard']}")
        log(
            f"health[after-reset]: build={h2['os']['value']['build']}.{h2['os']['value']['revision']} "
            f"arch={h2['os']['value']['architecture']} secureBoot={h2['secureBoot']['value']} "
            f"vbsStatus={h2['deviceGuard']['value']['vbsStatus']} run={rel(health2_run)}"
        )
        counts_reset, counts_reset_run = counts("counts-after-reset")
        after_reset, after_reset_path, after_reset_run = capture("after-reset")
        compare_paths("after-reset", before, after_reset, ["computer.value.systemUuid"])
        new_uuid = str(after_reset["computer"]["value"]["systemUuid"]).upper()
        expect(new_uuid != orig_uuid, "fresh clone System UUID did not change after reset")
        log(f"after reset: new clone SMBIOS System UUID {orig_uuid} -> {new_uuid} (only diff)")

        fw2_run, fw2_res, _ = lab.exec_logged("work", ["bcdedit.exe", "/enum", "firmware"], timeout=60, label="after-reset-firmware-entries")
        fw2_out, fw2_err = fw2_res.text()
        expect(fw2_res.ok, f"bcdedit /enum firmware failed rc={fw2_res.returncode}: {(fw2_err or fw2_out).strip()[:200]}")
        for needle in ("HWID Lab UEFI", "hwidlab\\smbios.efi", "hwidlab\\hello.efi", "smbios.efi"):
            expect(needle.lower() not in fw2_out.lower(), f"custom firmware entry/file reference {needle!r} survived reset")
        log("after reset: bcdedit /enum firmware has no HWID Lab UEFI entries")

        esp_run, esp_out, _ = run_ps("collect-smbios-after-reset", UEFI_DIR / "collect-smbios.ps1", timeout=90)
        expect("--- S:\\EFI\\hwidlab missing ---" in esp_out, f"ESP hwidlab directory still present after reset: {esp_out[-400:]!r}")
        log("after reset: ESP has no \\EFI\\hwidlab directory (app/config/report absent)")

        marker_cmd = r"if exist C:\ProgramData\hwidlab\uefi\smbios.efi (echo uefi-stage-present) else (echo uefi-stage-absent)"
        marker_run, marker_res, _ = lab.exec_logged("work", ["cmd.exe", "/c", marker_cmd], timeout=60, label="after-reset-uefi-stage-check")
        marker_out, marker_err = marker_res.text()
        expect(marker_res.ok and "uefi-stage-absent" in marker_out, f"staged UEFI files still present after reset: {(marker_out + marker_err)!r}")
        log("after reset: work-clone C:\\ProgramData\\hwidlab\\uefi staging directory gone (fresh clone)")

        step(
            "after-reset",
            reset_run=rel(reset2_run),
            health_run=rel(health2_run),
            counts_run=rel(counts_reset_run),
            capture_run=rel(after_reset_run),
            baseline=rel(after_reset_path),
            system_uuid_before=orig_uuid,
            system_uuid_after=new_uuid,
            firmware_entries_run=rel(fw2_run),
            esp_check_run=rel(esp_run),
            stage_check_run=rel(marker_run),
        )

        verdict = "OK"
        log(
            "verdict: OK - SMBIOS probe/patch is observable in Windows (raw table byte-identical + 8 identifier paths "
            "derived from seed), reverts on a normal reboot, the chain=skip firmware-idle failure is recovered by "
            "stop --kill + start without a reset, and vmctl reset discards the custom firmware entry and ESP files "
            "(only the new clone's System UUID differs)"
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
            "label": "phase3-series",
            "vm": cfg.work_vm,
            "started_utc": started_utc,
            "finished_utc": finished,
            "elapsed_s": elapsed,
            "verdict": verdict,
            "error": error_text,
            "expected": {
                "seed": SEED,
                "derived": exp,
                "uuid_raw": seed_uuid_raw.hex(),
                "patched_changed": PATCHED_CHANGED,
                "patched_values": expected_patched,
                "original_baseline_values": ORIGINAL_BASELINE_VALUES,
                "raw_bytes": {"probe": ORIG_RAW_LEN, "patch": PATCHED_RAW_LEN},
                "windows_raw_bytes": {"probe": ORIG_RAW_LEN + 8, "patch": PATCHED_RAW_LEN + 8},
                "counts": EXPECTED_COUNTS,
            },
            "steps": steps,
            "series_run": rel(run_dir),
        }
        (run_dir / "meta.json").write_text(json.dumps(meta, indent=2) + "\n", encoding="utf-8")
        print(f"series run: {run_dir}", flush=True)
    return return_code


if __name__ == "__main__":
    raise SystemExit(main())
