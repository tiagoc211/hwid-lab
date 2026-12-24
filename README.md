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

## What is set up

| Piece | Where |
|---|---|
| Project repo | `~/dev/hwid-lab` (git; private GitHub `tiagoc211/hwid-lab`) |
| Python env | `~/dev/hwid-lab/.conda` (Python 3.12 + click/pyyaml/rich/pytest; editable install) |
| Launcher | `~/dev/hwid-lab/vmctl` |
| Config | `~/dev/hwid-lab/config/lab.yaml` |
| Run logs / evidence | `~/dev/hwid-lab/runs/<UTC>-<label>/` (gitignored) |
| VM bundles | `~/Library/Containers/com.utmapp.UTM/Data/Documents/*.utm` |

### VMs

| Role | Name | State |
|---|---|---|
| Source (read-only) | `EyeLine Windows 11 QA` | your existing Win11 ARM64 VM; never modified by `vmctl` |
| Base (golden) | `HWID Lab Base` | pristine clone of the source, normally stopped |
| Work (disposable) | `HWID Lab Work` | deleted & re-cloned by `vmctl reset` |

Everything installs into the repo-local `.conda` env or inside the VMs. Nothing
is installed globally on the Mac. Deleting `.conda/` removes all Python tooling.

## Quick start

```sh
cd ~/dev/hwid-lab
./vmctl doctor               # host/UTM/VM/disk checks
./vmctl reset                # fresh work VM, test signing enabled (~2.5 min)
./vmctl health               # guest health JSON (saved to runs/last-health.json)
./vmctl exec -- cmd.exe /c ver
./vmctl run-ps lab/Health.ps1
./vmctl logs --last 10
./vmctl reset                # roll back to a fresh clone
```

Run `./vmctl --help` or `./vmctl <command> --help` for all commands. Tests:
`./.conda/bin/python -m pytest`.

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

Host free space was ~52 GiB at setup. APFS copy-on-write makes VM clones cheap:
`du` reports ~26 GiB for both base and work bundles, yet cloning barely moved
host free space until the clone booted and wrote.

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
  hardware". Anti-cheat/ban outcomes cannot be tested in a VM at all.
- The guest currently has no compiler/WDK; see `docs/roadmap.md` for the next
  phases. `AGENTS.md` documents this state and how to update it.
