# Test plan and matrix execution guide

Tracking sheet: `lab/TestMatrix.csv` (columns `Case,Scope,Check,Repetitions,
Procedure,Expected,Result,Run UTC,Target label,OS build and revision,
Architecture,Firmware and devices,Security state,Tool build,Actual,Evidence
path,Notes`). Keep the header. Update only result columns.

## Grading

| Result | Meaning |
|---|---|
| `Pass` | Expected outcome observed, repeatable in the VM; evidence linked. |
| `Partial` | Works only for QEMU virtual hardware/VM paths; cannot be concluded for real hardware. |
| `Fail` | Observed behavior contradicts expected, or bug check / hang / data lost. |
| `Blocked` | Cannot run yet (missing toolchain, driver, dump, x64 target…). |
| `Not run` | Planned, untouched. |

Every row that is run gets: `Run UTC` (from `runs/<stamp>` name or `meta.json`),
target label (`HWID Lab Work` or base/source as applicable), OS build and
revision (from `runs/last-health.json`: `os.build` + `os.revision`),
`Architecture` (`ARM64`), `Firmware and devices` (QEMU virt / OVMF-ish secure
EDK2 / vTPM / NVMe / virtio-net), `Security state` (SecureBoot false/true,
testsigning, VBS 0), `Tool build` (commit + script name), `Actual`, and
`Evidence path` (`runs/<stamp>-<label>/`).

## Evidence checklist for any run

1. `./vmctl health` JSON (build/rev, arch, secureBoot, VBS, dumpMode, counts) —
   saved automatically to `runs/last-health.json` and per-run `health.json`.
2. `runs/<run>/meta.json` + `stdout.txt` + `stderr.txt` for every command.
3. Before/after identifier capture (JSON or text) saved under the linked run
   directory (pull from guest if generated there).
4. For failures: `meta.json` timed_out/exit_code, and BSOD dump file pulled
   before reset if present.

## Running the cases

Reset before each series unless the case says otherwise:

```sh
cd ~/dev/hwid-lab
./vmctl reset
./vmctl health --out runs/baseline-health.json
```

### LAB-00 — Restore rehearsal

Power down and restore a full duplicate; boot succeeds and expected protections
are observed.

```sh
./vmctl stop --vm work --kill
./vmctl reset
./vmctl health
```

Expected: reset finishes, `guest agent ready`, `testsigning verified: True`,
health shows `secureBoot.value = false`, `deviceGuard.vbsStatus = 0`.
Record the reset run dir (`runs/<stamp>-reset-work`).

### LAB-01 — Health baseline

Run `Health.ps1` before each series; architecture/build match and security
checks report known state.

```sh
./vmctl reset
./vmctl health --out runs/baseline-health.json
```

Expected: ARM64, Windows 11 Home, build 26300.x; `secureBoot.value=false`;
`deviceGuard.vbsStatus=0`; `dumpMode=3`; `disks.count=1`; `adapters=1`;
`memoryDevices=1`. `tpm` is expected to report `unknown` with
`TpmWmiException` on this image — note it rather than failing the case.

### LAB-02 — Host bounds and framing

Run sanitized `--self-test` on the Mac for the portable C++ reader.

```sh
clang++ -std=c++17 -Wall -Wextra -Werror -pedantic \
  -fsanitize=address,undefined lab/Inventory.cpp -o /tmp/inventory
/tmp/inventory --self-test
```

Expected: exit 0, "PASS: framing, …". Already validated on the host during
setup; re-run after every change to `Inventory.cpp`.

### LAB-03 — Native Windows build

Run `--self-test` and `--fixture` on Windows ARM64; exit 0 for each and fixture
counts `1/1/1/2` with end marker and no trailing bytes.

Blocked until the guest toolchain is set up (see `docs/roadmap.md` Phase 1).
Once a compiler is available: build `Inventory.cpp`, push the binary with
`./vmctl push`, run via `./vmctl exec -- <guest path> --self-test` and
`--fixture`.

### LAB-04 — Repeatability

Run `--counts` 10 times with no device changes; stable counts, no framing
errors or unresolved warnings.

Blocked until LAB-03 works. Loop 10× via `./vmctl run-ps` or `./vmctl exec`,
save the combined output under one run directory.

### LAB-05 — Restart

Capture health and counts before and after each of 3 restarts; same expected
security state and counts.

```powershell
# reboot from the guest side (utmctl exec may return nonzero — expected)
./vmctl exec -- cmd.exe /c shutdown /r /t 0 /f
# wait for the agent to come back (new boot time, test signing still on)
./vmctl start --vm work --timeout 240
./vmctl health
```

Expected after each reboot: `SecureBoot=false` (default profile),
`testsigning Yes` (`./vmctl exec -- bcdedit.exe /enum "{current}"`), same health
counts. (Health capture before/after + counts tool once LAB-03 works.)

### LAB-06 — Cold boot

Full shutdown and power-on ×3, capturing health and counts. Stable fields, no
recovery prompt.

```sh
./vmctl stop --vm work --request    # escalates to kill after 30s
./vmctl start --vm work --timeout 240
./vmctl health
```

Repeat 3×. Expected: clean boot every time, health matches baseline, no BitLocker
recovery (none enabled), test signing still enabled.

### LAB-07 — Independent firmware view

Compare trusted shell counts with Windows counts. Blocked until a UEFI shell /
our UEFI app can run in the work VM (Phase 3); any discrepancy must be explained
or marked `Partial`.

### LAB-08 — Absent vendor hardware

Check inventory coverage without physical peripherals; absence recorded as
unavailable and no invented data.

Run the inventory reader in the guest (after LAB-03) and compare to
`Get-CimInstance` classes; expect QEMU virtual IDs only (no real GPU/DIMM/SPD,
no vendor NIC/disk data). Mark `Partial` for any identifier class that only
exists as virtual hardware.

### LAB-09..LAB-12 — Driver lab and crash analysis

`LAB-09` PnP/IO 20 cycles, `LAB-10` unload evidence, `LAB-11` targeted Driver
Verifier, `LAB-12` dump readiness with matching symbols.

Blocked until Phase 4 (ARM64 driver + WDK toolchain + dump analysis tooling).
Use `./vmctl reset` between cycles; pull `C:\Windows\Minidump\*.dmp` and
`C:\Windows\MEMORY.DMP` with `./vmctl pull` before resetting after a bug check.
Guest `dumpMode=3` already set.

### LAB-13 / LAB-14 — Native x64 regression

Blocked until an x64 target exists (mini-PC or cloud VM). Record exact
firmware, OS revision, device and driver for every row.

### LAB-15 — Rollback

At end of a series: preserve artifacts, then restore baseline.

```sh
./vmctl logs --last 5                   # note evidence dirs to keep
./vmctl reset                           # fresh work clone
./vmctl health                          # matches baseline
./vmctl prune --keep 20 --yes           # prune old runs, keep evidence for matrix rows
```

Expected: baseline startup, security and health state restored; no lab change
survives outside intentionally preserved `runs/` evidence.

## Quick smoke suite (≈5 min)

```sh
./vmctl reset && ./vmctl health && ./vmctl exec -- cmd.exe /c ver \
  && ./vmctl exec -- powershell.exe -NoProfile -Command \
     "try { Confirm-SecureBootUEFI } catch { \$_.Exception.Message }" \
  && ./vmctl exec -- bcdedit.exe /enum "{current}" | grep -i testsigning
```
