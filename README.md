# hwid-lab

This Windows lab has two test environments. The default is a disposable
Windows 11 ARM64 VM on an Apple Silicon Mac, managed through `vmctl`.
For real-hardware testing, the user linked a dedicated Windows 11 x64 laptop
to the project thread through T3 Code. The laptop retains its state across
sessions. `vmctl reset` affects only the work VM.

- **Agent operating manual:** [`AGENTS.md`](AGENTS.md) — read this first.
- **Roadmap & architecture constraints:** [`docs/roadmap.md`](docs/roadmap.md)
- **Test matrix execution guide:** [`docs/test-plan.md`](docs/test-plan.md)
- **Tracking sheet:** [`lab/TestMatrix.csv`](lab/TestMatrix.csv)
- **Guest health probe:** [`lab/Health.ps1`](lab/Health.ps1)
- **Portable SMBIOS inventory reader:** [`lab/Inventory.cpp`](lab/Inventory.cpp)
- **Read-only identifier baseline capture:** [`lab/capture-baseline.ps1`](lab/capture-baseline.ps1)
- **Guest MSVC build + test driver:** [`lab/build-inventory.ps1`](lab/build-inventory.ps1)
- **Phase 2 user-mode identifier tool:** [`lab/HwidCtl.cpp`](lab/HwidCtl.cpp)
- **HwidCtl build + selftest driver:** [`lab/build-hwidctl.ps1`](lab/build-hwidctl.ps1)
- **Phase 2 repeatable VM series:** [`experiments/phase2_series.py`](experiments/phase2_series.py)
- **Phase 3 UEFI SMBIOS app:** [`lab/uefi/SmbiosUefi.c`](lab/uefi/SmbiosUefi.c) + [`lab/uefi/`](lab/uefi/) helpers
- **Phase 3 laptop harness:** [`lab/laptop/phase3-realhw.ps1`](lab/laptop/phase3-realhw.ps1)
- **Phase 3 repeatable VM series:** [`experiments/phase3_series.py`](experiments/phase3_series.py)
- **Phase 4 KMDF sample driver:** [`lab/driver/HwidEcho.c`](lab/driver/HwidEcho.c) + [`lab/driver/`](lab/driver/) helpers
- **Toolchain provisioning (run once into base):** [`lab/provision-toolchain.ps1`](lab/provision-toolchain.ps1)

## What is set up

| Piece | Where |
|---|---|
| Project repo | `~/dev/hwid-lab` (git; private GitHub `tiagoc211/hwid-lab`) |
| Python env | `~/dev/hwid-lab/.conda` (Python 3.12 + click/pyyaml/rich/pytest; editable install) |
| Launcher | `~/dev/hwid-lab/vmctl` |
| Config | `~/dev/hwid-lab/config/lab.yaml` |
| Run logs / evidence | `~/dev/hwid-lab/runs/<UTC>-<label>/` (gitignored) |
| VM bundles | `~/Library/Containers/com.utmapp.UTM/Data/Documents/*.utm` |
| Guest toolchain | in `HWID Lab Base` (so every `vmctl reset` clone inherits it): VS 2022 Build Tools 17.14 (MSVC 14.44 ARM64/x64), Windows 11 SDK 10.0.26100.0, WDK 10.0.26100.6584 |

### VMs

| Role | Name | State |
|---|---|---|
| Source (read-only) | `EyeLine Windows 11 QA` | your existing Win11 ARM64 VM; never modified by `vmctl` |
| Base (golden) | `HWID Lab Base` | pristine clone of the source with the guest toolchain, normally stopped |
| Work (disposable) | `HWID Lab Work` | deleted & re-cloned from base by `vmctl reset` |

The Mac uses the repo-local `.conda` environment. Deleting `.conda/` removes
the lab's Python tools. The guest toolchain stays inside the VMs.

## VM quick start

```sh
cd ~/dev/hwid-lab
./vmctl doctor               # host/UTM/VM/disk checks
./vmctl reset                # fresh work VM, test signing enabled (~1 min)
./vmctl health               # guest health JSON (saved to runs/last-health.json)
./vmctl capture-baseline --out runs/before.json   # read-only identifier snapshot
./vmctl push --vm work lab/Inventory.cpp 'C:\ProgramData\hwidlab\Inventory.cpp'
./vmctl run-ps --vm work --timeout 600 --label build-inventory lab/build-inventory.ps1
./vmctl exec -- cmd.exe /c ver
./vmctl logs --last 10
./vmctl reset                # roll back to a fresh clone
```

Run `./vmctl --help` or `./vmctl <command> --help` for all commands. Tests:
`./.conda/bin/python -m pytest` (31 tests).

## Guest toolchain and baseline capture

`lab/provision-toolchain.ps1` downloads Microsoft's official bootstrappers with
`Invoke-WebRequest`, installs VS 2022 Build Tools (workload `VCTools`, ARM64 and
x64 toolchains, Windows 11 SDK 26100), then the WDK 26100, and writes
`C:\ProgramData\hwidlab\toolchain-report.json`. It also freezes Windows Update
(`Start=4`, `NoAutoUpdate=1`). It ran once against the golden base (~6 min, ~10.5
GB real disk use, 23.4 GB free in guest); do not run it in the work clone
expecting it to persist.

In any work clone:

```sh
./vmctl push --vm work lab/Inventory.cpp 'C:\ProgramData\hwidlab\Inventory.cpp'
./vmctl run-ps --vm work --timeout 600 --label build-inventory lab/build-inventory.ps1
```

compiles `Inventory.cpp` with `cl.exe` ARM64 (`/W4 /WX /O2`), runs `--self-test`,
`--fixture` (counts 1/1/1/2) and `--counts` ten times (stable
`system:1, board:0, chassis:1, memoryDevice:1` on QEMU/OVMF; the VM has no
SMBIOS Type 2 baseboard record).

`./vmctl capture-baseline` runs the read-only `lab/capture-baseline.ps1` and
stores a JSON snapshot of identifiers (SMBIOS/computer, registry/ProductId/
MachineGuid/HW profile GUID/SQM telemetry MachineId, volumes and disk
serials/GUIDs, NTFS VBR boot-sector serial, NIC MAC/IP, ARP cache, GPU, CPU,
memory, TPM, monitors, USB) in `runs/<run>/baseline.json` and
`runs/last-baseline.json`. `./vmctl diff-baseline BEFORE AFTER [--include-volatile]`
lists changed/added/removed dotted paths. `utc`, `os.value.lastBootUTC`, the
`arp` neighbor cache and `network.value[*].ifIndex` are ignored unless
`--include-volatile`. The SMBIOS Type 1 System UUID equals the UTM VM UUID, so
it is stable within a clone but changes on every `vmctl reset` (expected).

## Phase 2 — user-mode identifier layer

`lab/HwidCtl.cpp` is our own C++17 user-mode tool (MSVC ARM64 `/W4 /WX /O2`)
that journals, applies and restores identifiers reachable without a kernel
driver:

- `HKLM\SOFTWARE\Microsoft\Cryptography\MachineGuid`
- every existing `HwProfileGuid` under
  `HKLM\SYSTEM\CurrentControlSet\Control\IDConfigDB\Hardware Profiles\*`
- `HKLM\SOFTWARE\Microsoft\SQMClient\MachineId` (telemetry ID)
- the C: NTFS volume boot-sector serial (8 bytes at offset `0x48`, full
  512-byte write + flush through `\\.\C:`; C: is BitLocker XTS-AES128 unlocked
  in this image, and that path yields the decrypted NTFS view)
- a static `Permanent` ARP neighbor for the default gateway on the active
  interface (per-boot; reboot clears it)

```sh
./vmctl reset
./vmctl push --vm work lab/HwidCtl.cpp 'C:\ProgramData\hwidlab\HwidCtl.cpp'
./vmctl run-ps --vm work --timeout 600 --label build-hwidctl lab/build-hwidctl.ps1
./vmctl exec --vm work --timeout 120 -- 'C:\ProgramData\hwidlab\hwidctl.exe' apply --seed demo-1
./vmctl exec --vm work --timeout 120 -- 'C:\ProgramData\hwidlab\hwidctl.exe' status --json
./vmctl exec --vm work --timeout 120 -- 'C:\ProgramData\hwidlab\hwidctl.exe' restore
```

Values derive deterministically from `--seed TEXT` via SHA-256 with domain
separation (`hwidlab/hwidctl/v1/`); without `--seed` a random 16-byte hex seed
is generated. Originals are written atomically and flushed to
`C:\ProgramData\hwidlab\hwidctl-journal.tsv` before any mutation: `restore`
undoes records in reverse order and removes the journal only on full success;
a second `apply` while a journal exists fails with exit code 3; a failed
`apply` rolls back in-process (`HWIDCTL_FAIL_AFTER=N` is a test-only fault
injection hook). `apply` changes registry values and the raw VBR serial
immediately, while the mounted Win32 volume serial refreshes only after a
reboot. After `restore` + reboot, default baseline diffs are zero again. The
static ARP entry interrupts guest network until `restore` or reboot by design
(`vmctl` stays reachable through qemu-ga's virtio-serial channel).

Run the whole repeatable series (reset → health → baseline → build/selftest →
apply → conflict check → reboot → verify 5-path diff → restore → reboot →
zero diffs + gateway ping → fault-injected rollback → second apply/reboot →
reset without restore → only new clone System UUID differs) with:

```sh
./.conda/bin/python experiments/phase2_series.py     # ~8-10 min, writes runs/<stamp>-phase2-series/
```

See `docs/test-plan.md` for the detailed procedure and `lab/TestMatrix.csv`
rows `LAB-16..LAB-20` for recorded evidence.

### Real x64 laptop validation

The dedicated laptop (Windows 11 Home 26200.9457 x64, Secure Boot on, BitLocker
off, Defender on) ran the Phase 2 cycles with `lab/laptop/phase2-realhw.ps1`:
x64 `HwidCtl` build (46 checks PASS), ARP-only auto-restore, injected-failure
rollback, a registry+volume two-reboot cycle, and the full all-layers cycle
(apply 5 journal records → reboot → 5 identity paths changed → restore 5
records → reboot → zero default baseline diffs; status matches clean except
volatile `arp.interfaceIndex`). Windows reassigns adapter `ifIndex` across
boots on physical hardware, so `network.value[*].ifIndex` is now volatile in
baseline diffs. Defender detected the unsigned x64 exe as
`Behavior:Win32/Persistence.A!ml` after restore; the user-approved exclusion
for `C:\ProgramData\hwidlab` and a rebuild let the final status check pass.
Raw evidence is kept locally under `runs/realhw/` (gitignored). See
[`docs/test-plan.md`](docs/test-plan.md#real-hardware-validation--dedicated-x64-laptop-2026-12-2425)
and `lab/laptop/`. This is native user-mode coverage only; native firmware
(the x64 UEFI image on the laptop), kernel (LAB-09..12) and full native
regression (LAB-13/14) remain open. The ARM64 VM firmware view (LAB-07) is
covered by Phase 3 below.

## Phase 3 — UEFI / SMBIOS layer

`lab/uefi/SmbiosUefi.c` is our own freestanding UEFI application (MSVC
`/SUBSYSTEM:EFI_APPLICATION`, no EDK2/CRT) built in-guest by
`lab/uefi/build-smbios.ps1` for ARM64 (default) and x64. It runs as a
**firmware boot application**: `lab/uefi/stage-smbios.ps1` copies it to the ESP
with a config file and arms a copied `{bootmgr}` entry via
`bcdedit /set {fwbootmgr} bootsequence`; the firmware runs it once, the app
writes a report + raw table to the ESP and chainloads
`\EFI\Microsoft\Boot\bootmgfw.efi` (returning to firmware idles instead of
booting Windows).

Modes (in `\EFI\hwidlab\smbios-config.txt`): `probe` (report + raw table only),
`patch` (rewrite a copy of the table from `seed`: Type 1 serial/UUID/SKU/family,
Type 2 serial, Type 3 serial, populated Type 17 serial/part — empty DIMM slots
with Size 0 are skipped; reinstall via `InstallConfigurationTable` in runtime
pages below 4 GiB), `copy` (unchanged relocated table), plus
`fields=<bitmask>` (default `0x1F`, all fields) and `chain=skip` diagnostics.
Windows accepts the rebuilt table: `GetSystemFirmwareTable('RSMB')` equals the
app's `smbios-raw-after.bin` byte-for-byte and the baseline diff is exactly the
SMBIOS-derived paths — 8 on QEMU/OVMF (no Type 2 baseboard), 9 on the HP OMEN
laptop (adds baseboard serial: system UUID, system/BIOS serial, system SKU,
system family, baseboard, chassis, DIMM serial + part). A normal reboot without
the app restores the original table with zero diffs (volatile, no journal).

```sh
./vmctl reset
./vmctl push --vm work lab/uefi/SmbiosUefi.c 'C:\ProgramData\hwidlab\uefi\smbios.c'
./vmctl run-ps --vm work --timeout 300 --label build-smbios lab/uefi/build-smbios.ps1
./vmctl capture-baseline --out runs/before.json
./vmctl run-ps --vm work --timeout 90 --label stage-patch lab/uefi/stage-smbios.ps1 -- -Mode patch -Seed demo-1
# reboot in-guest (shutdown /r /t 0 /f), sleep ~8, ./vmctl start --vm work --timeout 300
./vmctl run-ps --vm work --timeout 90 --label collect lab/uefi/collect-smbios.ps1
./vmctl run-ps --vm work --timeout 90 --label dump-windows lab/uefi/dump-windows-smbios.ps1
./vmctl capture-baseline --out runs/patched.json && ./vmctl diff-baseline runs/before.json runs/patched.json
./.conda/bin/python experiments/phase3_series.py     # ~10 min, writes runs/<stamp>-phase3-series/
```

The series runs from reset: build ARM64+x64 → probe boot (report/raw table ==
Windows raw table, counts and baseline unchanged) → patch boot (8 derived paths,
Windows raw table == raw-after, `mssmbios\Data\SMBiosData` 465 B) → normal
reboot (original table back, zero diffs) → recovery drill (`chain=skip`: app
returns to firmware, agent never answers; `vmctl stop --vm work --kill` +
`./vmctl start --vm work` boots Windows without a reset) → `vmctl reset` (only
the new clone's System UUID differs; no `HWID Lab UEFI` firmware entry and no
ESP `\EFI\hwidlab` files). Latest green VM run: `runs/20261225T050123Z-phase3-series/`
(ARM64 30,720 B, x64 26,624 B, `fields=0x1F`). See
[`docs/test-plan.md`](docs/test-plan.md) for the procedure and
`lab/TestMatrix.csv` rows `LAB-07`, `LAB-21..LAB-26`.

### Real laptop (HP OMEN 15-dc0xxx, AMI BIOS F.09) — validated

With the user's approval the laptop's Secure Boot was disabled in BIOS and test
signing enabled; Secure Boot stays off, testsigning on, BitLocker off. The x64
image (`smbios-x64.efi`, 26,624 B) was delivered over a temporary LAN relay and
driven by `lab/laptop/phase3-realhw.ps1` from the laptop's T3 thread:

- **Probe:** the HP table has 51 structures / 3477 B, SMBIOS 3.2 with both
  SMBIOS3 and SMBIOS 2.x entry points, a 72-char Type 41 string, a 16-string
  record and an empty Type 17 slot — which forced parser limits to 255-byte
  strings / 24 strings and populated-only DIMM indexing. After the fix:
  `parse rc=0`, raw-before == Windows `RSMB` payload (3485 B with header).
- **Patch** (seed `phase3-laptop`, `fields=0x1F`): `applied=8 skipped=1` (empty
  DIMM slot skipped), table 3477 → 3461 B, both SMBIOS3 and SMBIOS2 entry points
  installed rc 0, Windows raw 3469 B == `raw-after` + header, baseline diff =
  exactly the 9 seed-derived paths. A plain reboot reverts to the original table
  (baseline diff 0).
- **Auto-every-boot:** the laptop's firmware boot order is now `HWID Lab UEFI
  SMBIOS` first, `{bootmgr}` second, then the HP entries. Two plain reboots
  (`auto1`, `auto2`) ran the app in patch mode automatically with the same
  9-path diff and Windows == `raw-after` — the laptop behaves like a permanent
  SMBIOS spoofer while the real firmware flash is untouched. To stop it, run
  `lab/laptop/phase3-realhw.ps1 -Step bootorder -Move after-bootmgr` (then
  delete the entry / ESP folder if desired). Real per-boot firmware noise:
  4 bytes in Type 4 CPU voltage/speed and one Type 219 OEM field.
- Raw evidence stays local under `runs/realhw/phase3/` (`p3-*`). Not exercised
  on the laptop: the `chain=skip` recovery drill and `vmctl reset` (VM-only);
  other OEM firmware, other SMBIOS 2.x implementations and kernel-level
  identifiers (disk serial, NIC MAC, GPU) remain open (Phase 4/5).

## Phase 4 — kernel driver (in progress)

`lab/driver/HwidEcho.c` is our own minimal non-PnP KMDF driver (no EDK2/WDF
templates), built with the WDK 26100 for ARM64 (work VM) and x64 (laptop) by
`lab/driver/build-hwidecho.ps1`. It creates `\Device\HwidEcho`
(`\\.\HwidEcho`) and answers two METHOD_BUFFERED IOCTLs: `0x00222000` PING
(ABI/driver version, magic, request count) and `0x00222004` ECHO (copies the
input buffer). `lab/driver/sign-hwidecho.ps1` creates a local self-signed
code-signing cert (`CN=HWID Lab Test Signing`, trusted in `LocalMachine\Root`),
signs the `.sys` and verifies the signature. `lab/driver/hwidecho-test.ps1`
installs the kernel service, starts it, exercises PING/ECHO, stops it,
verifies the device is gone, and deletes the service (`-Action cycles -Cycles N`
repeats start/stop).

Validated so far: VM ARM64 smoke + 20/20 cycles + targeted standard Driver
Verifier (smoke + 10/10 cycles, no bug check, cleared on next boot); laptop x64
smoke `SMOKE_OK=True` with its own test cert. Evidence:
`runs/20261225T054421Z-hwidecho-smoke`, `runs/20261225T054510Z-hwidecho-cycles`,
`runs/20261225T054943Z-hwidecho-verifier-smoke`,
`runs/20261225T055017Z-hwidecho-verifier-cycles`. See
[`docs/test-plan.md`](docs/test-plan.md) `LAB-09..12` and
[`docs/roadmap.md`](docs/roadmap.md).

### Disk-serial filter (`HwidDisk`) — first kernel identifier logic (2026-12-26)

`lab/driver/HwidDisk.c` is a plain WDM **DiskDrive class upper filter**
(`UpperFilters = partmgr,HwidDisk`; boot-start service `HwidDisk`), installed
by `lab/driver/install-hwiddisk.ps1` (`install|uninstall|status`; a reboot
attaches/detaches it) and built by `lab/driver/build-hwiddisk.ps1`. It
intercepts `IRP_MJ_DEVICE_CONTROL` `IOCTL_STORAGE_QUERY_PROPERTY`
(`StorageDeviceProperty`) responses and overwrites the serial string in the
returned `STORAGE_DEVICE_DESCRIPTOR` in place with a stable derived token:
`SHA-256("hwidlab/disk/v1/" + seed + ":" + original_serial_trimmed)` → first
12 symbols over Crockford base32. Seed:
`HKLM\SYSTEM\CurrentControlSet\Services\HwidDisk\Parameters\Seed` (REG_SZ).

- **VM (ARM64, seed `phase4-disk-vm`):** after install + reboot exactly 3
  baseline paths changed — `disks[0].serialNumber`, `gpt[0].serialNumber`,
  `physicalDisks[0].serialNumber` → `Q939FXYXET5D` (= Python re-derivation);
  uninstall + reboot → serial reverted, baseline diff 0.
- **Laptop (HP OMEN x64, seed `phase4-disk-laptop`):** after install + reboot
  exactly 6 paths changed — both disks × (Win32_DiskDrive, Get-Disk,
  Get-PhysicalDisk) serials: HGST HDD → `6HQH5ASA72RF`, Samsung NVMe →
  `N94TE828WKJ1` (= Python re-derivation). No other baseline path changed.
- Evidence: VM `runs/phase4/vm-disk-before.json`, `vm-disk-after.json`,
  `vm-disk-after2.json`, `vm-disk-reverted.json`, run logs
  `runs/20261226T*`; laptop `runs/realhw/phase3/p3-diskpatch-baseline-before.json`.
  Matrix: `LAB-27` (VM + laptop).
- Not covered yet: raw pass-through serial reads (`IOCTL_ATA_PASS_THROUGH`
  IDENTIFY DEVICE, `IOCTL_SCSI_PASS_THROUGH` INQUIRY VPD 0x80, NVMe Identify),
  model/vendor strings, GPU, memory; the laptop revert cycle
  (uninstall + reboot) was not run.

### Current identifier-layer state on the laptop (2026-12-26)

- UEFI SMBIOS layer: auto-patches every boot — 9 baseline paths (UUID, system
  serial, BIOS serial, SKU, family, baseboard serial, chassis serial, DIMM
  serial/part).
- User-mode layer (persistent, journaled, no-ARP): 3 registry paths
  (MachineGuid, HwProfileGuid, SQM MachineId) + C: NTFS volume boot-sector
  serial (mounted serial updates after reboot) — 5 paths.
- Kernel disk-serial filter (`HwidDisk`, seed `phase4-disk-laptop`): 6 paths
  (2 disks × `disks.serialNumber`, `gpt.serialNumber`,
  `physicalDisks.serialNumber`).
- Kernel disk filter v2/v5 (`HwidDisk`, x64 v5): disk serial/firmware/model/
  friendlyName/UniqueId on both disks (18 paths incl. raw pass-through
  surfaces: SCSI INQUIRY std/VPD 0x80/VPD 0x83, ATA IDENTIFY, UniqueId binary
  NAA/EUI). Win32_DiskDrive `model`/`pnpDeviceId` remain original.
- User-mode layer v2 (`HwidCtl`): all fixed NTFS volumes (C:, D:, E:) and GPU
  display `DeviceDesc`/`Mfg` (2 paths: `gpu.name`, `adapterCompatibility`) —
  journaled, restore reverts.
- NIC MAC (`lab/mac-spoof.ps1`): Wi-Fi 2 and Ethernet 2 (2 paths, `02-…`
  tokens; Intel Wi-Fi needs `Ndi\Params\NetworkAddress` exposure, created by
  the script). Bluetooth PAN untouched.
- All layers now share **one master seed** `laptop-master-20261226-d4c1e7a9`
  (SMBIOS ESP config, `HwidDisk` seed, `hwidctl` journal, `mac-spoof`).
- Total vs the clean laptop baseline: **40 spoofed identifier paths**
  (9 SMBIOS, 3 registry, 6 volumes, 18 disk, 2 GPU, 2 MAC) + 2 volatile IPv4
  fields; the diff also shows an unrelated Windows Update OS build change
  (26200.9457/25H2 → 26300.10251/26H2).
- Not yet covered: `disks[i].model`/`pnpDeviceId`, GPU driver version/date/
  VideoProcessor/PNPDeviceID, Bluetooth PAN MAC, NVMe protocol-specific
  Identify (unsupported by this Windows stack), HwidDisk laptop revert drill
  and 20-cycle run (VM: 10/10 Driver Verifier cycles). ARP is per-boot and off
  by default in the persistent layer. Undo NIC MAC: `lab/mac-spoof.ps1 -Action
  revert`; restarting Wi-Fi drops a T3 session carried over Wi-Fi ~10–20 s.
- Undo: `hwidctl.exe restore` (user-mode journal) + reboot; remove `HwidDisk`
  from `UpperFilters` with `install-hwiddisk.ps1 -Action uninstall` + reboot;
  `lab/laptop/phase3-realhw.ps1 -Step bootorder -Move after-bootmgr` + reboot
  (SMBIOS). No firmware flash is written.

## How Secure Boot / test signing works here

UTM's QEMU backend has no separate Secure Boot toggle. From UTM's source, it
boots the `-secure` EDK2 firmware whenever the VM's `TPMDevice` is enabled, and
Secure Boot is only *enforced* once keys are enrolled. UTM also caches VM configs
in memory, so editing `TPMDevice` in `config.plist` on disk is not reliably
picked up while UTM is running.

`vmctl reset` therefore leaves the vTPM and secure firmware intact and swaps the
clone's `Data/efi_vars.fd` for UTM's keyless `edk2-arm-vars.fd` template. The
firmware starts in **UEFI Setup Mode**:

- `Confirm-SecureBootUEFI` reports `False` (Secure Boot not enforced)
- the vTPM stays attached
- `bcdedit /set testsigning on` succeeds and persists across reboot
- `reset` performs the reboot and verifies `testsigning Yes`

Verified in the work clone on Windows 11 ARM64 build 26300. Use
`./vmctl reset --keep-secure-boot` for the opposite profile (Microsoft keys
enrolled, `SecureBoot=True`, test signing skipped).

## Disk management

Host free space was ~52 GiB at setup and is ~40.8 GiB after the guest toolchain
(VS Build Tools + SDK + WDK live in the base, ~10.5 GB real host usage; the
guest has ~23.4 GB free). APFS copy-on-write makes VM clones cheap: `du`
reports ~34.1 GiB for both base and work bundles, yet cloning barely moves host
free space until the clone boots and writes.

- At most **one base + one working clone** ever exist; never create snapshots or
  extra VMs.
- `./vmctl prune --keep 20 --yes` deletes old run logs (default `prune_keep: 20`).
- `./vmctl disk` / `./vmctl doctor` show real free space and bundle sizes.
- `vmctl reset` refuses to clone when host free space is below `min_free_gib`
  (8 GiB in `config/lab.yaml`).

## Removing the Mac and VM setup

These steps leave the laptop and its T3 Code setup in place.

1. In UTM (or with care): delete `HWID Lab Work` and `HWID Lab Base`; leave
   `EyeLine Windows 11 QA` untouched.
2. `rm -rf ~/dev/hwid-lab` (removes repo, `.conda`, `runs/`).
3. Delete the private GitHub repo `tiagoc211/hwid-lab` if desired.

The lab installs no global packages, launch agents or system settings on the Mac.

## Scope and honest limits

- The fast VM is **ARM64**: good for harness work, user-mode/registry code, UEFI
  experiments and (later) ARM64 test-signed drivers. It cannot load x64 kernel
  drivers.
- A VM only exposes QEMU virtual hardware; "works in VM" ≠ "works on real
  hardware". Anti-cheat/ban outcomes cannot be tested in a VM at all. On this
  image QEMU/OVMF reports no SMBIOS Type 2 baseboard and no monitors, memory
  modules are virtual, and the SMBIOS System UUID is the UTM VM UUID (changes
  every `vmctl reset`).
- Phase 1 (guest MSVC/SDK/WDK toolchain, read-only baseline capture/diff,
  `Inventory.cpp` built and tested in-guest), Phase 2 (own user-mode journaled
  registry/volume/ARP identifier layer with rollback and VM series) and Phase 3
  (own UEFI SMBIOS probe/patch app: validated in the ARM64 VM and on the real
  HP OMEN x64 laptop, where it now patches SMBIOS on every boot and chainloads
  Windows) are complete. See [the roadmap](docs/roadmap.md) for the remaining
  ARM64/x64 kernel driver and the other identifier layers (disk serial, NIC
  MAC, GPU, more registry IDs).
- Phase 2 is complete in the ARM64 VM and passed on the dedicated x64 laptop
  (user-mode registry/volume/ARP layer, journaled and reversible; zero default
  baseline diffs after restore + reboot). On the laptop, Windows Defender
  flagged the unsigned x64 tool as `Behavior:Win32/Persistence.A!ml` after
  restore; a user-approved exclusion for `C:\ProgramData\hwidlab` let the
  final checks finish. Raw laptop evidence stays local in `runs/realhw/`.
  Live anti-cheat testing is outside the scope of both targets.
