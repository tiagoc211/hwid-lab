# hwid-lab

A disposable Windows VM lab for building and testing **our own** HWID spoofer
from scratch on an Apple Silicon Mac. One agent (or human) drives everything
through a single CLI, `vmctl`, which wraps UTM 5's `utmctl`. Every experiment
starts from a pristine clone and ends by throwing the clone away.

- **Agent operating manual:** [`AGENTS.md`](AGENTS.md) — read this first.
- **Roadmap & architecture constraints:** [`docs/roadmap.md`](docs/roadmap.md)
- **Test matrix execution guide:** [`docs/test-plan.md`](docs/test-plan.md)
- **Tracking sheet:** [`lab/TestMatrix.csv`](lab/TestMatrix.csv)
- **Guest health probe:** [`lab/Health.ps1`](lab/Health.ps1)
- **Portable SMBIOS inventory reader:** [`lab/Inventory.cpp`](lab/Inventory.cpp)
- **Read-only identifier baseline capture:** [`lab/capture-baseline.ps1`](lab/capture-baseline.ps1)
- **Guest MSVC build + test driver:** [`lab/build-inventory.ps1`](lab/build-inventory.ps1)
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

Everything installs into the repo-local `.conda` env or inside the VMs. Nothing
is installed globally on the Mac. Deleting `.conda/` removes all Python tooling.

## Quick start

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
`./.conda/bin/python -m pytest` (27 tests).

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
MachineGuid/HW profile, volumes and disk serials/GUIDs, NIC MAC/IP, ARP cache,
GPU, CPU, memory, TPM, monitors, USB) in `runs/<run>/baseline.json` and
`runs/last-baseline.json`. `./vmctl diff-baseline BEFORE AFTER [--include-volatile]`
lists changed/added/removed dotted paths. `utc`, `os.value.lastBootUTC` and the
`arp` neighbor cache are ignored unless `--include-volatile`. The SMBIOS Type 1
System UUID equals the UTM VM UUID, so it is stable within a clone but changes
on every `vmctl reset` (expected).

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

## Removing the lab completely

1. In UTM (or with care): delete `HWID Lab Work` and `HWID Lab Base`; leave
   `EyeLine Windows 11 QA` untouched.
2. `rm -rf ~/dev/hwid-lab` (removes repo, `.conda`, `runs/`).
3. Delete the private GitHub repo `tiagoc211/hwid-lab` if desired.

No global packages, launch agents, or system settings are installed.

## Scope and honest limits

- The fast VM is **ARM64**: good for harness work, user-mode/registry code, UEFI
  experiments and (later) ARM64 test-signed drivers. It cannot load x64 kernel
  drivers.
- A VM only exposes QEMU virtual hardware; "works in VM" ≠ "works on real
  hardware". Anti-cheat/ban outcomes cannot be tested in a VM at all. On this
  image QEMU/OVMF reports no SMBIOS Type 2 baseboard and no monitors, memory
  modules are virtual, and the SMBIOS System UUID is the UTM VM UUID (changes
  every `vmctl reset`).
- Phase 1 is complete (guest MSVC/SDK/WDK toolchain, read-only baseline
  capture/diff, `Inventory.cpp` built and tested in-guest; see
  `lab/TestMatrix.csv` and `docs/roadmap.md`). Next: Phase 2 user-mode /
  registry / volume identifier layer. The guest now has a compiler and WDK, but
  no identifier-modifying code or ARM64 driver has been written yet.
