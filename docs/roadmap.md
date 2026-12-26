# Roadmap and architecture constraints

This document is the working plan for building our own Windows HWID spoofer with
an autonomous agent loop. It adapts the read-only engineering roadmap supplied
at project start (SMBIOS inventory, driver reliability, crash analysis) to the
two lab environments. The ARM64 VM runs under UTM 5.0.9 QEMU/HVF on the Mac.
The user linked a dedicated Windows 11 x64 laptop to the project thread
through T3 Code for physical hardware coverage.

## Ground rules

- Own code only; no prebuilt binaries or third-party spoofers/cleaners.
- Use the work VM by default. The dedicated laptop is the only physical
  target. Real service accounts and live anti-cheat tests remain out of scope.
- Start VM experiments with `./vmctl reset`. The laptop is persistent and
  outside the VM reset workflow.
- Keep evidence under `runs/` and label results by target in `lab/TestMatrix.csv`.
  Limit conclusions to the hardware and configuration actually tested.

## Environment ranking (for this Mac: M5, 16 GiB, 53 GiB free at start)

| Rank | Environment | Speed | Use |
|---|---|---|---|
| 1 | UTM Windows 11 ARM64 (QEMU/HVF, vTPM, secure firmware) | Fast | Daily loop: user-mode, registry/volume, UEFI, ARM64 drivers |
| 2 | Dedicated Windows 11 x64 laptop linked through T3 Code | Native | Physical hardware coverage and native user-mode testing |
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

### Phase 1 — Guest toolchain, baseline capture, read-only inventory (DONE, 2026-12-24)

Goal: be able to compile and run our own code in the work guest and capture a
complete before/after identifier snapshot.

- **Toolchain decision:** option 1, installed once into the golden base by
  `lab/provision-toolchain.ps1` so every `vmctl reset` clone inherits it and no
  separate "dev" VM is needed (fits the 2-VM disk budget). Installed with
  Microsoft's official bootstrappers: VS 2022 Build Tools 17.14.38010.16
  (MSVC 14.44.35207, ARM64 + x64 + x86), Windows 11 SDK 10.0.26100.0, WDK
  10.0.26100.6584; Windows Update services frozen (`Start=4`, `NoAutoUpdate=1`).
  Cost: ~10.5 GB real host usage; guest free 23.4 GB. Evidence:
  `runs/20261224T063859Z-provision-toolchain`, report
  `C:\ProgramData\hwidlab\toolchain-report.json`.
- `lab/build-inventory.ps1` compiles `lab/Inventory.cpp` with MSVC ARM64
  (`/std:c++17 /W4 /WX /O2`) in the guest and runs `--self-test`, `--fixture`
  and `--counts` ×10. Verified in base (also after reboot) and in reset work
  clones; host Apple clang ASan+UBSan self-test/fixture also passes.
- `lab/capture-baseline.ps1` + `vmctl capture-baseline` / `diff-baseline`
  produce a read-only JSON snapshot (SMBIOS/computer, registry ProductId/
  MachineGuid/hardware-profile GUID, volumes/disk serials/GUIDs, NIC MAC/IP,
  ARP, GPU, CPU, memory, TPM, monitors, USB) and path-level diffs. Volatile
  capture time, last boot time and ARP neighbor cache are ignored by default.
- **Environment facts recorded:** QEMU/OVMF SMBIOS has Type 1 / chassis / 1
  memory device, **no Type 2 baseboard** (`board:0`, `Win32_BaseBoard` fields
  null), no WMI monitors; the SMBIOS Type 1 UUID is the UTM VM UUID and
  changes on every reset; TPM WMI probe reports `unknown`/`TpmWmiException`.
- `LAB-00`..`LAB-06` Pass, `LAB-08` Partial (virtual hardware only), `LAB-15`
  Pass (dirty markers including MachineGuid removed by reset; only the
  reset-assigned SMBIOS UUID differs afterwards).
- **Exit criteria met:** reproducible guest build; baseline JSON captured across
  resets (repeat capture identical; after reset identical except new clone
  UUID); matrix rows updated with evidence.

### Phase 2 — User-mode / registry / volume identifiers (ARM64 VM + x64 laptop complete, 2026-12-24/25)

**Dedicated x64 laptop — complete (user-mode).** Windows 11 Home 26200.9457
x64, Secure Boot on, testsigning off, VBS 0, BitLocker off, TPM ready,
Defender on. x64 `HwidCtl` built with MSVC (`PASS: 46 checks`), and
`lab/laptop/phase2-realhw.ps1` passed the ARP-only cycle, injected-failure
rollback, the registry+volume two-reboot cycle, and the full all-layers cycle
(apply 5 journal records → reboot → 5 identity paths changed → restore 5
records → reboot → zero default baseline diffs). Windows reassigns
`network.value[*].ifIndex` at boot on physical hardware, so it is now treated
as volatile like the ARP cache. Defender flagged the unsigned exe as
`Behavior:Win32/Persistence.A!ml` after restore; with user approval the lab
folder was excluded and the binary rebuilt to finish the status check.
Evidence stays local under `runs/realhw/` (gitignored); see
[`docs/test-plan.md`](test-plan.md#real-hardware-validation--dedicated-x64-laptop-2026-12-2425).
The results below describe the ARM64 VM, which remains the default loop.

Goal: reversible, self-documenting identifier changes for everything reachable
without kernel or firmware, verified through the read-only baseline capture.

- **`lab/HwidCtl.cpp`** (C++17, MSVC ARM64 `/W4 /WX /O2`, links `ws2_32`,
  `iphlpapi`, `bcrypt`, `advapi32`): `apply [--seed TEXT] [--skip-registry]
  [--skip-volume] [--skip-arp]`, `restore`, `status [--json]`, `selftest`,
  `version`, `help`. Exit codes: 0 ok, 1 failure, 2 usage, 3 journal conflict.
  - `MachineGuid` (`HKLM\SOFTWARE\Microsoft\Cryptography`), every existing
    `HwProfileGuid` under `HKLM\SYSTEM\CurrentControlSet\Control\IDConfigDB\
    Hardware Profiles\*` (currently `0001`; `0000` has no value), and
    `HKLM\SOFTWARE\Microsoft\SQMClient\MachineId` (telemetry ID).
  - NTFS C: VBR serial: 8 bytes at offset `0x48` (64-bit little-endian),
    patched with a full 512-byte read-modify-write + flush on `\\.\C:`.
  - ARP: flush the IPv4 neighbor cache and add a static `Permanent` neighbor
    entry mapping the default gateway IP to a locally administered spoofed MAC
    on the active interface (per-boot; reboot clears it).
- **Identifier derivation:** optionally seeded (`--seed TEXT`); without a seed
  a random 16-byte seed is generated and printed. Values are deterministic
  SHA-256 outputs with domain separation (`hwidlab/hwidctl/v1/`): lowercase
  UUIDv4 for MachineGuid and `{lowercase}` HwProfileGuid, `{UPPERCASE}` UUIDv4
  for the SQM MachineId, 8 random bytes for the volume serial, and `02:`-prefixed
  locally administered unicast MAC for the ARP entry.
- **Journal and rollback:** `C:\ProgramData\hwidlab\hwidctl-journal.tsv`
  (tab-separated, header `# hwidctl journal v1`, seed line, typed records with
  hex-encoded original data) is written atomically and flushed before any
  mutation. `apply` refuses to run while a journal exists (exit 3);
  `restore` undoes records in reverse order and removes the journal only after
  every step succeeds; a failed `apply` rolls back in-process from the journal.
  `HWIDCTL_FAIL_AFTER=N` (test hook) forces a failure after N applied steps to
  exercise rollback; verified with N=3 and N=4.
- **BitLocker finding:** C: is BitLocker-encrypted (XTS-AES 128, used-space
  only, Protection Off, unlocked, no protectors). `\\.\C:` exposes the
  decrypted NTFS view, so the patched VBR serial is visible after reboot with
  `chkdsk` clean; `\\.\PhysicalDrive0` exposes FVE ciphertext and is never
  used.
- **Reboot semantics:** registry changes are immediate; the mounted Win32
  volume serial refreshes only after reboot (raw VBR serial changes
  immediately). After `restore` the raw VBR is restored immediately while the
  mounted serial stays cached until reboot; after restore + reboot all default
  baseline paths are identical again. The static ARP entry breaks guest
  network until restore or reboot by design; `restore` deletes it, flushes the
  cache and re-resolves the real gateway MAC (`SendARP`); gateway ping is True
  after restore + reboot.
- **Baseline probes extended** (`lab/capture-baseline.ps1`):
  `registry.telemetryMachineId` and `volumeBootSectors` (`deviceId`, `oemId`,
  `serial64` 16-hex 64-bit LE VBR serial).
- **Tests:** `lab/build-hwidctl.ps1` compiles + runs `selftest` (46 checks:
  hex/UTF-8/UUID/derive/serial/MAC/journal/registry strings/decimal/patch) and
  read-only `status`; `experiments/phase2_series.py` runs the full repeatable
  series from `vmctl reset`: health → baseline → build/selftest → apply → diff
  (4 registry/VBR paths) → journal conflict (exit 3) → reboot → diff (adds
  mounted volume serial) → restore → diff (mounted serial cached only) →
  reboot → zero diffs + gateway ping → failure injection at step 4 → rollback
  clean/zero diffs → second apply → reboot → `vmctl reset` without restore →
  new clone differs only in SMBIOS System UUID, journal/exe absent. Evidence:
  green series run `runs/20261224T172501Z-phase2-series/` (`summary.txt`,
  `meta.json`), child runs in its `meta.json`; manual evidence
  `runs/baseline-p2-*.json` and the per-step `*-apply*`, `*-restore`,
  `*-status*`, `*-reboot*` run directories.
- **Exit criteria met:** user-mode registry, NTFS volume serial and per-boot ARP
  changes are journaled, reversible, rollback-safe on injected failure and
  discarded by `vmctl reset`; matrix rows updated with the green series and
  child evidence.

### Phase 3 — UEFI / SMBIOS layer (DONE, 2026-12-25)

Plan was: build a UEFI application that inspects and can patch SMBIOS tables
exposed by QEMU before Windows boots, verify it in-guest and prove recovery.

- `lab/uefi/SmbiosUefi.c` (own freestanding UEFI app, MSVC
  `/SUBSYSTEM:EFI_APPLICATION`, no EDK2/CRT; built in-guest for ARM64 and x64
  by `lab/uefi/build-smbios.ps1`) runs as a one-shot firmware boot application
  (`bcdedit /copy {bootmgr}` + path override + `{fwbootmgr} bootsequence`;
  `lab/uefi/stage-smbios.ps1`). It parses the SMBIOS 3.0 table (and 2.x when
  present), writes a report + raw before/after tables to the ESP, and
  chainloads `\EFI\Microsoft\Boot\bootmgfw.efi` with `LoadImage`/`StartImage`
  because returning to firmware idles instead of continuing to Windows.
- Patch mode rewrites a copy of the table from a seed: Type 1 serial, UUID,
  SKU and family; Type 2 serial; Type 3 serial; populated Type 17 serial and
  part number (Size != 0; empty slots skipped). Rebuilt table + SMBIOS3/2.1
  entry point(s) are allocated as `EfiRuntimeServicesData` below 4 GiB
  (`AllocateMaxAddress`) and installed with `InstallConfigurationTable`
  (`EfiLoaderData` pages were reclaimed by Windows and made `mssmbios` reject
  the table — see `docs/test-plan.md`). Default `fields=0x1F` (all fields).
  Parser limits: 192 structures, 24 strings/record, 255-byte strings (raised
  from 16/64 for the HP table's 72-char Type 41 string and 16-string record).
- **VM:** Windows accepts the rebuilt table: `GetSystemFirmwareTable('RSMB')`
  payload equals the app's `smbios-raw-after.bin` byte-for-byte (376 → 457
  bytes, `mssmbios\Data\SMBiosData` 384 → 465 bytes) and the baseline diff is
  exactly 8 SMBIOS-derived paths (`applied=7 skipped=1`; no Type 2 in OVMF).
  Counts are unchanged (`system=1, board=0, chassis=1, memoryDevice=1`). A
  normal reboot restores the original table with zero diffs; no journal is
  needed. Recovery proven: `chain=skip` makes the app return to firmware which
  idles (agent never answers); `vmctl stop --vm work --kill` + `vmctl start
  --vm work` boots Windows directly because the one-shot `bootsequence` was
  consumed, and `vmctl reset` discards the custom firmware entry and staged ESP
  files (only the new clone's System UUID differs).
- **HP OMEN x64 laptop (AMI BIOS F.09, SMBIOS 3.2, SMBIOS3 + 2.x EPS):** with
  the user's approval Secure Boot was disabled in BIOS and test signing enabled
  (`lab/laptop/phase3-realhw.ps1`; x64 `smbios-x64.efi` 26624 B). Probe: 51
  structures / 3477 B, `parse rc=0`, raw-before == Windows payload. Patch (seed
  `phase3-laptop`): `dimms=1 applied=8 skipped=1` (empty DIMM slot skipped),
  3477 → 3461 B, both entry points installed rc 0, Windows raw 3469 B ==
  `raw-after` + header, baseline diff = 9 seed-derived paths (adds
  `Win32_BaseBoard` serial). Plain reboot reverts (raw 3485 B, diff 0).
  **Auto-every-boot:** `{fwbootmgr}` displayorder = HWID Lab entry first,
  `{bootmgr}` second, HP entries after; two plain reboots (`auto1`, `auto2`)
  auto-ran patch mode with identical 9-path diffs and Windows == `raw-after`.
  The laptop now behaves like a permanent SMBIOS spoofer on every boot while
  firmware flash is untouched (`-Step bootorder -Move after-bootmgr` reverts to
  plain Windows boots).
- Green VM series: `runs/20261225T050123Z-phase3-series/`
  (`experiments/phase3_series.py`: reset → build
  ARM64+x64 → probe → patch → normal-reboot revert → recovery drill → reset).
  Manual/VM evidence: `runs/phase3/` (`probe1/`, `patch1/` failed allocation,
  `patch2/` fixed, `chainskip/`). Laptop raw evidence: `runs/realhw/phase3/`
  (`p3-before-*`, `p3-probe2-*`, `p3-patch2-*`, `p3-revert-*`, `p3-auto1-*`,
  `p3-auto2-*`). Matrix: `LAB-07`, `LAB-21..LAB-26` Pass on the laptop, plus
  the VM rows. Scope: QEMU/OVMF and this HP OMEN; other OEM firmware, other
  SMBIOS 2.x implementations and live anti-cheat detection are untested; the
  laptop `chain=skip` drill was not run.
- **Exit criteria met:** SMBIOS changes are observable in-guest before/after,
  reproducible from reset, and validated on real HP OMEN hardware including
  auto-every-boot; boot-loop/firmware-idle recovery is proven in the VM.

### Phase 4 — Kernel driver (ARM64 VM + x64 laptop, test signing)

- Both targets now allow our own test-signed drivers for lab use: the ARM64
  work VM (`vmctl reset`) and the HP OMEN x64 laptop (Secure Boot disabled by
  the user, testsigning on; `Confirm-SecureBootUEFI` False, BitLocker off).
- WDK 10.0.26100.1+ supports ARM64 and x64 targets. Start from a minimal KMDF
  driver (Echo-style) and a user-mode loader; load/unload under the test-signed
  profile. Iterate in the ARM64 VM, then validate x64 natively on the laptop.
- Exercise load/unload cycles, Driver Verifier, crash-dump capture + analysis
  (WinDbg on a second machine/VM or offline `cdb`/WinDbg via a cloud/analysis
  VM; host is macOS).
- Then add identifier logic (disk/NIC/GPU-related and memory patching) mindful
  of PatchGuard/HVCI/VBS (VBS status 0 currently in guest) and clean unload.
- Fill `LAB-09`..`LAB-12`.
- **Exit:** driver loads/unloads cleanly with Verifier, no leaks/BSODs; changes
  verified before/after; rollback via reset.

**Progress (2026-12-25):** minimal KMDF non-PnP echo driver `lab/driver/HwidEcho.c`
+ `build-hwidecho.ps1` + `sign-hwidecho.ps1` + `hwidecho-test.ps1`:
- `\Device\HwidEcho` / `\\.\HwidEcho`, two METHOD_BUFFERED IOCTLs (PING/PING
  struct + ECHO buffer copy); loads as kernel service `HwidEcho`.
- ARM64 build 11264 B in the VM; x64 build 11776 B in the VM. Signed with a
  local self-signed test code-signing cert (trusted in `LocalMachine\Root`).
- VM: smoke `SMOKE_OK=True`; 20/20 start/PING/stop/PING cycles; targeted
  Driver Verifier (`/standard /driver HwidEcho.sys`) smoke + 10/10 cycles, no
  bug check, `verifier /reset` + reboot → flags 0.
- Laptop x64: signed on the laptop with its own test cert; smoke
  `SMOKE_OK=True` (PING/ECHO OK, stop removes device, delete clean). 20-cycle
  and Verifier runs are VM-only so far.
- `LAB-09` Partial (non-PnP control device, no PnP add/remove), `LAB-10`
  Partial (no trace; unload shown by sc stop + device gone), `LAB-11` Pass,
  `LAB-12` Blocked (no dump/WinDbg session yet).
- Still to do: identifier logic (disk serial, NIC MAC, GPU, memory), user-mode
  loader for the eventual IOCTL interface, crash-dump capture/analysis, PnP
  sample/cycle + laptop verifier runs.

**Progress (2026-12-26) — first kernel identifier logic: `HwidDisk` disk-serial
filter.** `lab/driver/HwidDisk.c` (plain WDM DiskDrive class upper filter, boot
service `HwidDisk`, installed via `install-hwiddisk.ps1`, built by
`build-hwiddisk.ps1`). Intercepts `IOCTL_STORAGE_QUERY_PROPERTY`
(`StorageDeviceProperty`) and patches `STORAGE_DEVICE_DESCRIPTOR.SerialNumberOffset`
in place with `Crockford32(SHA-256("hwidlab/disk/v1/" + seed + ":" + orig), 12)`;
seed in `Services\HwidDisk\Parameters\Seed`.
- VM (seed `phase4-disk-vm`): after install + reboot exactly 3 baseline paths
  changed (`disks[0]`, `gpt[0]`, `physicalDisks[0]` serialNumber) →
  `Q939FXYXET5D` = Python re-derivation; uninstall + reboot → reverted, diff 0.
- Laptop (seed `phase4-disk-laptop`): after install + reboot exactly 6 paths
  changed (2 disks × the three serial surfaces): HGST `6HQH5ASA72RF`, NVMe
  `N94TE828WKJ1` = Python re-derivation; all other baseline fields unchanged.
  Laptop revert cycle not run (filter left active). Laptop total vs clean
  baseline: 9 SMBIOS + 5 user-mode + 6 disk = 20 paths.
- Matrix: `LAB-27` (VM + laptop). Evidence: `runs/phase4/vm-disk-*.json`,
  laptop `runs/realhw/phase3/p3-diskpatch-baseline-before.json`.
- Still to do: raw pass-through disk serials (ATA IDENTIFY / SCSI VPD 0x80 /
  NVMe Identify), model strings, GPU, memory; dump analysis (`LAB-12`).

**Progress (2026-12-26) — NIC MAC layer (`lab/mac-spoof.ps1`) and the HwidNet
LWF negative result.**
- `lab/mac-spoof.ps1` (`apply|revert|status`, journal
  `C:\ProgramData\hwidlab\mac-journal.json`): derives `02` +
  `SHA-256("hwidlab/net/v1/" + seed + ":" + orig12lower)[0:5]` and writes it as
  the `NetworkAddress` REG_SZ on the adapter class key. Realtek Ethernet already
  exposes that keyword; the Intel AC 9560 Wi-Fi driver hides
  `Ndi\Params\NetworkAddress`, so the script creates that parameter definition
  (ParamDesc/default/LimitText/Optional/type/UpperCase) when missing.
- Laptop (seed `phase4-net-laptop`): Wi-Fi 2 → `02-F9-E1-A7-99-F1`, Ethernet 2 →
  `02-B7-CA-12-19-C2`; baseline diff vs pre-MAC = both `network.value[i].mac`
  paths (+ volatile IPv4); `-Action revert` → baseline diff 0. Total laptop vs
  clean: 22 paths (9 SMBIOS + 5 user-mode + 6 disk + 2 MAC). Matrix `LAB-28`
  (Pass, laptop). Evidence `runs/realhw/phase3/p3-p4apply-baseline-before.json`,
  `p3-p4revert-baseline-before.json`, `p3-diskpatch-baseline-before.json`.
- `HwidNet` NDIS 6.30 LWF (LAB-29, VM only): fixed registration (UniqueName =
  NetCfgInstanceId GUID, INF mirrored on the MS netlwf sample), clone-and-forward
  OID handling and synchronous spoof answer; registers (InitLog step=3),
  attaches, handles OIDs (219 requests, 2 address hits) without crashing, but
  `Get-NetAdapter` / IP Helper still report the original MAC (NDIS caches the
  adapter MAC; LWF OID interception alone does not change it). Uninstalled from
  the VM, not deployed to the laptop, kept in the repo as an artifact.

**Progress (2026-12-26, later) — expanded disk + GPU + volumes + unified seed.**
- `HwidDisk` v2/v5 (VM `LAB-30`, laptop `LAB-31`): also patches
  `StorageDeviceProperty` vendor/product/revision strings, `UniqueId`/`IdProperty`
  identifiers (binary NAA/EUI payloads + ASCII runs), NVMe Identify Controller
  (protocol-specific property), SCSI INQUIRY std/VPD 0x80/VPD 0x83 (buffered +
  direct), ATA IDENTIFY (buffered + direct). VM baseline diff = 9 paths; Driver
  Verifier `/standard` 10/10 reboot cycles clean. Laptop: 18 disk paths
  (serial, firmware, model, friendlyName, UniqueId on both disks; HDD binary
  NAA `5000CCA8E6F401C1` -> `56E4F52813229371`), raw probes patched. Residual:
  Win32_DiskDrive `model`/`pnpDeviceId`; NVMe protocol-specific Identify
  returns err=1 on both VM and laptop (not supported by the stack).
- `HwidCtl` v2 (`LAB-32`, laptop): VBR serial for every fixed NTFS volume
  (C:, D:, E:) + GPU display PnP `DeviceDesc`/`Mfg` tokens (changes
  Win32_VideoController Name/AdapterCompatibility). Diff vs previous = exactly
  6 paths (D:/E: volumes + boot sectors, GPU name + AdapterCompatibility).
- Unified seed (`LAB-33`): `laptop-master-20261226-d4c1e7a9` used by SMBIOS
  ESP config, HwidDisk Parameters\Seed, hwidctl journal, mac-spoof journal.
  Final baseline vs clean baseline: 40 spoofed identifier paths (9 SMBIOS +
  3 registry + 6 volumes + 18 disk + 2 GPU + 2 MAC) + 2 volatile IPv4 + 2
  unrelated Windows Update OS fields (build 26300.10251 / 26H2).
- Remaining: `disks[i].model`/`pnpDeviceId`, GPU driverVersion/date/
  VideoProcessor/PNPDeviceID, Bluetooth PAN MAC, HwidDisk laptop revert drill +
  20-cycle run, formal `LAB-12`, Phase 5 `LAB-13`/`LAB-14`.

### Phase 5 — Native x64 target

- The dedicated laptop is available. The [native regression cases](test-plan.md#lab-13--lab-14--native-x64-regression)
  remain pending independently of the Phase 2 laptop results.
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
