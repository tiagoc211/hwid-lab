from __future__ import annotations

import json
import plistlib
import re
from datetime import datetime, timezone
from pathlib import Path

import pytest

from hwid_lab.lab import (
    GuardError,
    LabConfig,
    LabError,
    guard_clone_target,
    guard_delete_base,
    guard_delete_work,
    load_config,
    new_run_dir,
    patch_work_config,
    read_work_config,
    resolve_any_vm,
    resolve_mutable_vm,
    safe_label,
    validate_config,
    write_run,
)
from hwid_lab.utm import CmdResult


def make_cfg(tmp_path: Path, **overrides) -> LabConfig:
    values = dict(
        repo_root=tmp_path,
        utmctl=Path("/Applications/UTM.app/Contents/MacOS/utmctl"),
        source_vm="EyeLine Windows 11 QA",
        base_vm="HWID Lab Base",
        work_vm="HWID Lab Work",
        min_free_gib=8,
        start_timeout_s=300,
        exec_timeout_s=120,
        guest_root=r"C:\ProgramData\hwidlab",
        disable_secure_boot=True,
        enable_test_signing=True,
        reboot_timeout_s=300,
        prune_keep=20,
        runs_dir=tmp_path / "runs",
    )
    values.update(overrides)
    return LabConfig(**values)


# -- guards -----------------------------------------------------------------

def test_source_vm_can_never_be_mutated_or_deleted(tmp_path):
    cfg = make_cfg(tmp_path)
    with pytest.raises(GuardError):
        resolve_mutable_vm(cfg, "source")
    with pytest.raises(GuardError):
        guard_delete_work(cfg, cfg.source_vm)
    with pytest.raises(GuardError):
        guard_delete_base(cfg, cfg.source_vm)
    with pytest.raises(GuardError):
        guard_clone_target(cfg, cfg.source_vm)
    # Read-only resolution is allowed for status/doctor.
    assert resolve_any_vm(cfg, "source") == cfg.source_vm


def test_only_work_vm_is_deletable_via_work_guard(tmp_path):
    cfg = make_cfg(tmp_path)
    guard_delete_work(cfg, cfg.work_vm)  # allowed
    for bad in (cfg.base_vm, "Some Other VM", "", cfg.work_vm + " "):
        with pytest.raises(GuardError):
            guard_delete_work(cfg, bad)


def test_base_vm_only_deletable_through_base_guard(tmp_path):
    cfg = make_cfg(tmp_path)
    guard_delete_base(cfg, cfg.base_vm)  # allowed
    with pytest.raises(GuardError):
        guard_delete_base(cfg, cfg.work_vm)
    with pytest.raises(GuardError):
        guard_delete_base(cfg, cfg.source_vm)
    with pytest.raises(GuardError):
        guard_delete_base(cfg, "Random VM")


def test_clone_target_must_be_base(tmp_path):
    cfg = make_cfg(tmp_path)
    guard_clone_target(cfg, cfg.base_vm)  # allowed
    with pytest.raises(GuardError):
        guard_clone_target(cfg, cfg.work_vm)
    with pytest.raises(GuardError):
        guard_clone_target(cfg, cfg.source_vm)


def test_duplicate_vm_names_rejected(tmp_path):
    with pytest.raises(LabError):
        make_cfg(tmp_path, work_vm="HWID Lab Base")
    with pytest.raises(LabError):
        make_cfg(tmp_path, source_vm="EyeLine Windows 11 QA", base_vm="EyeLine Windows 11 QA")


# -- config loading -----------------------------------------------------------

def test_load_config_from_repo_layout(tmp_path):
    (tmp_path / "config").mkdir()
    (tmp_path / "config/lab.yaml").write_text(
        """
utmctl: /Applications/UTM.app/Contents/MacOS/utmctl
source_vm: EyeLine Windows 11 QA
base_vm: HWID Lab Base
work_vm: HWID Lab Work
min_free_gib: 7.5
guest_root: 'C:\\ProgramData\\hwidlab'
work:
  disable_secure_boot: true
  enable_test_signing: false
""",
        encoding="utf-8",
    )
    cfg = load_config(repo_root=tmp_path)
    assert cfg.base_vm == "HWID Lab Base"
    assert cfg.min_free_gib == 7.5
    assert cfg.enable_test_signing is False
    assert cfg.guest_path("foo.ps1") == r"C:\ProgramData\hwidlab\foo.ps1"
    assert cfg.runs_dir == tmp_path / "runs"


# -- run directories / logging ------------------------------------------------

def test_safe_label_and_unique_run_dirs(tmp_path):
    assert safe_label("exec: cmd.exe") == "exec-cmd.exe"
    assert safe_label("///") == "run"
    assert safe_label("") == "run"
    now = datetime(2026, 12, 24, 6, 0, 0, tzinfo=timezone.utc)
    a = new_run_dir(tmp_path / "runs", "health", now=now)
    b = new_run_dir(tmp_path / "runs", "health", now=now)
    c = new_run_dir(tmp_path / "runs", "health", now=now)
    assert a.name == "20261224T060000Z-health"
    assert b.name == "20261224T060000Z-health-2"
    assert c.name == "20261224T060000Z-health-3"


def test_write_run_persists_artifacts_and_meta(tmp_path):
    run_dir = new_run_dir(tmp_path / "runs", "unit")
    res = CmdResult(argv=["utmctl", "exec", "HWID Lab Work", "--cmd", "cmd.exe", "/c", "ver"], returncode=0, stdout="10.0\r\n", stderr="warn\n", duration_s=1.23456)
    meta = write_run(run_dir, kind="exec", vm="HWID Lab Work", result=res, guest_command=["cmd.exe", "/c", "ver"], label="unit")
    assert (run_dir / "stdout.txt").read_bytes() == b"10.0\r\n"
    assert (run_dir / "stderr.txt").read_bytes() == b"warn\n"
    on_disk = json.loads((run_dir / "meta.json").read_text())
    assert on_disk["exit_code"] == 0
    assert on_disk["duration_s"] == 1.235
    assert on_disk["guest_command"] == ["cmd.exe", "/c", "ver"]
    assert on_disk["vm"] == "HWID Lab Work"
    assert meta["kind"] == "exec"


# -- bundle config patching ---------------------------------------------------

def make_fake_bundle(tmp_path: Path) -> tuple[Path, Path]:
    bundle = tmp_path / "HWID Lab Work.utm"
    (bundle / "Data").mkdir(parents=True)
    cfg = {
        "Backend": "QEMU",
        "Information": {"Name": "HWID Lab Work", "UUID": "AAAA"},
        "QEMU": {"TPMDevice": True, "UEFIBoot": True, "Hypervisor": True, "MemorySize": 6144},
        "Network": [{"Hardware": "virtio-net-pci", "Mode": "Shared", "MacAddress": "52:54:B9:2B:BF:0B"}],
        "Sharing": {"DirectoryShareMode": "VirtioFS", "ClipboardSharing": True, "DirectoryShareReadOnly": False},
        "Input": {"UsbSharing": True, "MaximumUsbShare": 3},
    }
    (bundle / "config.plist").write_bytes(plistlib.dumps(cfg, fmt=plistlib.FMT_XML))
    (bundle / "Data/efi_vars.fd").write_bytes(b"vars-with-ms-keys")
    (bundle / "Data/tpmdata").write_bytes(b"tpm")
    (bundle / "Data/disk.qcow2").write_bytes(b"disk")
    template = tmp_path / "edk2-arm-vars.fd"
    template.write_bytes(b"keyless-template")
    return bundle, template


def test_patch_work_config_puts_uefi_in_setup_mode_and_keeps_tpm(tmp_path):
    bundle, template = make_fake_bundle(tmp_path)
    changes = patch_work_config(bundle, disable_secure_boot=True, keyless_vars_template=template)
    cfg = read_work_config(bundle)
    # vTPM + secure firmware stay enabled; the variable store is keyless.
    assert cfg["QEMU"]["TPMDevice"] is True
    assert cfg["QEMU"]["UEFIBoot"] is True
    assert cfg["QEMU"]["MemorySize"] == 6144
    assert (bundle / "Data/efi_vars.fd").read_bytes() == b"keyless-template"
    assert (bundle / "Data/tpmdata").exists()
    assert (bundle / "Data/disk.qcow2").exists()
    # Isolation hardening.
    assert cfg["Sharing"]["DirectoryShareMode"] == "None"
    assert cfg["Sharing"]["ClipboardSharing"] is False
    assert cfg["Input"]["UsbSharing"] is False
    assert changes["secure_boot"] == "setup-mode"
    assert changes["efi_vars.fd"] == "keyless-template:edk2-arm-vars.fd"
    # XML format preserved.
    assert (bundle / "config.plist").read_bytes().startswith(b"<?xml")


def test_patch_work_config_keep_secure_boot_preserves_keystore(tmp_path):
    bundle, template = make_fake_bundle(tmp_path)
    changes = patch_work_config(bundle, disable_secure_boot=False, keyless_vars_template=template)
    cfg = read_work_config(bundle)
    assert cfg["QEMU"]["TPMDevice"] is True
    assert (bundle / "Data/efi_vars.fd").read_bytes() == b"vars-with-ms-keys"
    assert cfg["Sharing"]["DirectoryShareMode"] == "None"
    assert cfg["Input"]["UsbSharing"] is False
    assert "efi_vars.fd" not in changes


def test_patch_work_config_requires_keyless_template(tmp_path):
    bundle, _ = make_fake_bundle(tmp_path)
    with pytest.raises(LabError):
        patch_work_config(bundle, disable_secure_boot=True, keyless_vars_template=None)
    with pytest.raises(LabError):
        patch_work_config(bundle, disable_secure_boot=True, keyless_vars_template=tmp_path / "missing.fd")
    # Original variable store must be untouched after a failed patch.
    assert (bundle / "Data/efi_vars.fd").read_bytes() == b"vars-with-ms-keys"


def test_patch_work_config_assigns_unique_mac(tmp_path):
    bundle, template = make_fake_bundle(tmp_path)
    changes = patch_work_config(bundle, disable_secure_boot=True, keyless_vars_template=template, mac="52:54:00:AB:CD:EF")
    cfg = read_work_config(bundle)
    assert cfg["Network"][0]["MacAddress"] == "52:54:00:AB:CD:EF"
    assert cfg["Network"][0]["Mode"] == "Shared"
    assert changes["MacAddress"] == "52:54:00:AB:CD:EF"


def test_fresh_mac_format_and_exclusions():
    from hwid_lab.lab import fresh_mac

    first = fresh_mac()
    assert re.fullmatch(r"52:54:00:[0-9A-F]{2}:[0-9A-F]{2}:[0-9A-F]{2}", first)
    assert fresh_mac({first.lower()}) != first
    # Exhausting a prefix pool would loop forever only if exclusion is absolute;
    # a single excluded value is always escaped here.
    assert fresh_mac({first}) != first


def test_patch_work_config_preserves_binary_plist_format(tmp_path):
    bundle, template = make_fake_bundle(tmp_path)
    cfg = read_work_config(bundle)
    (bundle / "config.plist").write_bytes(plistlib.dumps(cfg, fmt=plistlib.FMT_BINARY))
    patch_work_config(bundle, disable_secure_boot=True, keyless_vars_template=template)
    assert (bundle / "config.plist").read_bytes().startswith(b"bplist")
    assert (bundle / "Data/efi_vars.fd").read_bytes() == b"keyless-template"
