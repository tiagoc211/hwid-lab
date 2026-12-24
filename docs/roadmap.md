# Roadmap and architecture constraints

This document is the working plan for building our own Windows HWID spoofer with
an autonomous agent loop. It adapts the read-only engineering roadmap supplied
at project start (SMBIOS inventory, driver reliability, crash analysis) to the
actual lab: UTM 5.0.9 QEMU/HVF, Windows 11 ARM64, one working clone rebuilt from
a pristine base.

## Ground rules

- Own code only; no prebuilt binaries or third-party spoofers/cleaners.
- All testing inside disposable VMs; no real accounts or anti-cheat live tests.
- Every experiment starts from `./vmctl reset` and leaves evidence under `runs/`
  plus a row update in `lab/TestMatrix.csv`.
- A VM proves code paths on QEMU virtual hardware only. Real-hardware claims
  need native hardware evidence (`LAB-13`/`LAB-14`).

## Environment ranking (for this Mac: M5, 16 GiB, 53 GiB free at start)

| Rank | Environment | Speed | Use |
|---|---|---|---|
| 1 | UTM Windows 11 ARM64 (QEMU/HVF, vTPM, secure firmware) | Fast | Daily loop: user-mode, registry/volume, UEFI, ARM64 drivers |
| 2 | Used x64 mini-PC (or spare SSD) | Fast, native | Real x64 kernel driver validation and real-hardware evidence |
| 3 | Cloud x64 Windows VM with snapshots | Fast, paid | Occasional x64 regression testing |
| 4 | UTM x86_64 emulation (TCG) | Slow | One-off x64 smoke tests only, not a kernel dev loop |

## What VM results can and cannot establish

| Area | VM coverage | Needs physical hardware |
|---|---|---|
| SMBIOS tables / UEFI | Parsing, framing, patching in OVMF/QEMU | OEM firmware behavior, real table quirks |
| Storage | Filesystem/partition metadata, virtual NVMe | Real controller/device behavior |
| Windows registry | Extensive | OEM-specific configuration |
| Networking | Virtual NIC, ARP, registry | Physical NIC/offload behavior |
| GPU | Very limited (ramfb) | Vendor GPU paths (no NVIDIA passthrough on Apple Silicon) |
| TPM | vTPM presence/readiness | Real TPM endorsement/attestation |
| RAM | Firmware-reported inventory | Real DIMM/SPD behavior |
| USB / EDID | Partial | Representative peripherals/displays |
| Anti-cheat / bans | Not testable in any VM | Real hardware + live service; out of scope here |

## Phases

### Phase 0 — Harness and baseline (DONE, 2026-12-24)

- Repo at `~/dev/hwid-lab`, repo-local `.conda` env, git.
- `vmctl` CLI: `doctor`, `status`, `list`, `disk`, `clone-base`, `reset`,
  `start`, `stop`, `exec`, `run-ps`, `push`, `pull`, `health`, `logs`, `prune`.
- Base clone from `EyeLine Windows 11 QA` (source briefly stopped/restarted and
  verified alive; never modified).
- Work clone profile: vTPM kept, keyless variable store → UEFI Setup Mode
  (`Confirm-SecureBootUEFI` = False), `testsigning` on and verified across
  reboot. Alternate profile `--keep-secure-boot` verified (`SecureBoot=True`).
- `Health.ps1` works in the guest; artifacts logged per run.
- Unit tests for guards, config patching, logging, timeout/process-group kill.
- **Exit criteria met:** `./vmctl reset && ./vmctl health` succeeds unattended;
  original VM still `started`.

### Phase 1 — Guest toolchain, baseline capture, read-only inventory

Goal: be able to compile and run our own code in the work guest and capture a
complete before/after identifier snapshot.

- Decide how to get a compiler into the work VM. Options:
  1. Install Visual Studio Build Tools + Windows SDK/WDK for ARM64 inside a
     work clone (disk: guest has ~33 GB free; VS Build Tools + SDK is several
     GB). Keep installs out of the base unless a deliberate base-image decision
     is made; a reusable "dev" VM is not allowed under the 2-VM disk budget.
  2. Cross-compile host-side with clang/LLVM or `zig cc` for aarch64-windows
     (user-mode only unless we set up WDK libraries) and push binaries.
  3. Use PowerShell 5.1 `Add-Type` (C# compiled on the guest) for quick
     user-mode prototypes with no toolchain install.
- Compile `lab/Inventory.cpp` for Windows ARM64 (MSVC or clang-cl + Windows SDK
  headers; it only uses `GetSystemFirmwareTable('RSMB')`). Verify `--self-test`
  and `--fixture`; compare firmware table type counts with Windows observations.
- Write a baseline capture script (`Get-ComputerInfo`-free, targeted):
  MachineGuid, HardwareProfile GUIDs, volume serials/GUIDs, disk serials, NIC
  MAC/ARP, SMBIOS UUID/serial, GPU info, TPM state. Store before/after JSON in
  `runs/`.
- Fill `LAB-01`..`LAB-06`, `LAB-08` (health baseline, repeatability, restarts,
  cold boots, absent vendor hardware).
- **Exit:** reproducible guest build; baseline JSON captured across a reset;
  matrix rows updated with evidence.

### Phase 2 — User-mode / registry / volume identifiers

- Implement reversible, self-documenting changes for the identifiers reachable
  without kernel or firmware:
  - `HKLM\SOFTWARE\Microsoft\Cryptography\MachineGuid`
  - `HKLM\SYSTEM\CurrentControlSet\Control\IDConfigDB\Hardware Profiles\...`
  - volume serials (`volid`/`FSCTL_SET_VOLUME_BITMAP`? note: changing volume
    serials requires raw volume access / kernel or offline edit; assess per ID)
  - ARP cache cleanup / static entries for the virtual NIC
  - Windows error reporting / telemetry IDs as needed
- Every change must be reversible and tested via before/after capture; no
  destructive "cleaner" scripts.
- Tests: apply → capture → reboot → capture → reset; verify reset removes all
  traces. Update matrix rows.
- **Exit:** user-mode layer works repeatably in the VM and survives reboot where
  intended; evidence logged.

### Phase 3 — UEFI / SMBIOS layer (ARM64 first)

- Build a UEFI application (EDK2, `ArmVirtQemu` target, AArch64) that inspects
  and can patch SMBIOS tables exposed by QEMU before Windows boots.
- Boot it from the work VM (e.g., via UEFI shell or startup script in ESP;
  requires booting the clone with a way to run the app — evaluate UEFI shell
  ISO, `startup.nsh`, or network boot).
- Verify with `Inventory.cpp --counts` / Windows `GetSystemFirmwareTable` and
  WMI comparisons. Study differences between OVMF/QEMU SMBIOS and real
  AMI/Dell firmware; mark anything virtual-only as `Partial`.
- Recovery: if the clone boot-loops, `./vmctl reset`. Never touch the base.
- **Exit:** SMBIOS changes observable in-guest before/after, reproducible from
  reset; boot loop recovery proven.

### Phase 4 — ARM64 kernel driver (test signing)

- WDK 10.0.26100.1+ supports ARM64 targets. Start from a minimal KMDF driver
  (Echo-style) and a user-mode loader; load/unload under the test-signed profile.
- Exercise load/unload cycles, Driver Verifier, crash-dump capture + analysis
  (WinDbg on a second machine/VM or offline `cdb`/WinDbg via a cloud/analysis
  VM; host is macOS).
- Then add identifier logic (disk/NIC/GPU-related and memory patching) mindful
  of PatchGuard/HVCI/VBS (VBS status 0 currently in guest) and clean unload.
- Fill `LAB-09`..`LAB-12`.
- **Exit:** driver loads/unloads cleanly with Verifier, no leaks/BSODs; changes
  verified before/after; rollback via reset.

### Phase 5 — Native x64 target

- Acquire an x64 target (used mini-PC with spare SSD recommended; or pay-per-use
  cloud x64 VM with snapshots).
- Port driver/EFI to x64; run `LAB-13`/`LAB-14` on representative hardware.
- Only native-hardware evidence can support real-hardware claims.
- **Exit:** same test set passes on x64 target with OS build, firmware, devices
  and driver version recorded.

## Engineering constraints to keep in mind

- Avoid undocumented kernel structures and hardcoded build-specific offsets
  where possible; use signature scanning/version gating and document build
  ranges. Test across Windows updates.
- Treat Secure Boot, HVCI/VBS, driver blocklist and Driver Verifier as independent
  test dimensions. Guest currently reports `VBS status 0`, memory integrity off.
- Test signing only loads test-signed binaries when Secure Boot does not enforce
  policy; the default profile gives that. Real-machine deployment would need
  preproduction/attestation signing or user-side signing steps — out of scope
  for the lab loop, and test signing shows a desktop watermark.
- Never assume one successful load proves stability; repeat and reboot.
- Crash analysis from macOS: capture dumps with `vmctl pull` before reset; analyze
  with WinDbg in a separate Windows environment (later phase).
