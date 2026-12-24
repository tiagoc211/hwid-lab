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
3. Before/after identifier capture: `./vmctl capture-baseline --out
   runs/<name>.json` (read-only JSON; also stored in the run dir and
   `runs/last-baseline.json`) plus `./vmctl diff-baseline BEFORE AFTER`.
4. For failures: `meta.json` timed_out/exit_code, and BSOD dump file pulled
   before reset if present.

### Volatile fields and baseline diffs

`vmctl diff-baseline` compares flattened paths (`volumes.value[0].serialNumber`,
`registry.value.machineGuid`, …). It ignores by default:

- `utc` and `os.value.lastBootUTC` — wall clock / boot time;
- everything under `arp` — the IPv4 neighbor cache is runtime state (entries age
  between Reachable/Stale, gateways appear/drop out). Use `--include-volatile`
  when deliberately testing ARP entries.

`computer.value.systemUuid` is **not** ignored: QEMU exposes the UTM VM UUID
(`Information.UUID` in `config.plist`) as the SMBIOS Type 1 System UUID. It is
stable within one clone but a fresh `vmctl reset`/clone gets a new UUID, so
after a reset expect exactly that one difference against a baseline from the
previous clone; every other identifier path must match.

## Running the cases

Reset before each series unless the case says otherwise:

```sh
cd ~/dev/hwid-lab
./vmctl reset
./vmctl health --out runs/baseline-health.json
./vmctl capture-baseline --out runs/baseline-work.json
```

The guest toolchain (VS 2022 Build Tools / MSVC 14.44 ARM64, Windows SDK
26100, WDK 26100) is installed in the golden base and inherited by every reset
clone. Build/test the portable reader with:

```sh
./vmctl push --vm work lab/Inventory.cpp 'C:\ProgramData\hwidlab\Inventory.cpp'
./vmctl run-ps --vm work --timeout 600 --label build-inventory lab/build-inventory.ps1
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
Evidence: `runs/20261224T064347Z-reset-work` (clone with unique base MAC),
`runs/20261224T065608Z-reset-work` (reset after WinRE incident recovery),
`runs/20261224T070057Z-reset-work` (LAB-15).

### LAB-01 — Health baseline

Run `Health.ps1` before each series; architecture/build match and security
checks report known state.

```sh
./vmctl reset
./vmctl health --out runs/baseline-health.json
```

Expected (recorded): Windows 11 Home `26300.10251` ARM64; `secureBoot.value=false`;
`deviceGuard.vbsStatus=0`; `dumpMode=3`; `disks.count=1` (`gptCount=1`);
`adapters=1`; `memoryDevices=1`. `tpm` is expected to report `unknown` with
`TpmWmiException` (HRESULT 0x80284001) on this image — note it rather than
failing the case. Evidence: `runs/baseline-health.json`, run
`runs/20261224T064457Z-health`.

### LAB-02 — Host bounds and framing

Run sanitized `--self-test` and `--fixture` on the Mac for the portable C++
reader.

```sh
clang++ -std=c++17 -Wall -Wextra -Werror -pedantic \
  -fsanitize=address,undefined lab/Inventory.cpp -o /tmp/hwid-inventory-host
/tmp/hwid-inventory-host --self-test
/tmp/hwid-inventory-host --fixture
```

Expected: exit 0, `PASS: framing, all fixture prefixes, invalid lengths,
strings, unknown type, end marker, Windows envelope`; fixture
`{"source":"fixture","counts":{"system":1,"board":1,"chassis":1,"memoryDevice":2},"endMarker":true,"trailingBytes":0}`.
Re-run after every change to `Inventory.cpp`. Evidence:
`runs/20261224T063646Z-lab02-host-selftest` (Apple clang ASan+UBSan; steps in
`meta.json`, output in `stdout.txt`).

### LAB-03 — Native Windows build

Run `--self-test` and `--fixture` on Windows ARM64; exit 0 for each and fixture
counts `1/1/1/2` with end marker and no trailing bytes.

```sh
./vmctl push --vm work lab/Inventory.cpp 'C:\ProgramData\hwidlab\Inventory.cpp'
./vmctl run-ps --vm work --timeout 600 --label build-inventory lab/build-inventory.ps1
```

The script compiles `Inventory.cpp` with MSVC ARM64 (`/std:c++17 /EHsc /W4 /WX
/O2`), runs `--self-test`, `--fixture`, then `--counts` 10×. Expected: build
succeeds (`inventory.exe`), self-test PASS, fixture counts 1/1/1/2,
`SUMMARY: Inventory.cpp built with MSVC for ARM64; self-test + fixture passed;
--counts stable across 10 runs`. On QEMU/OVMF each Windows counts line is
`{"source":"windows","counts":{"system":1,"board":0,"chassis":1,"memoryDevice":1},"endMarker":true,"trailingBytes":0}`
(`board:0` because QEMU's SMBIOS table has no Type 2 baseboard record).
Evidence: `runs/20261224T064535Z-build-inventory-work`; base runs
`runs/20261224T063933Z-build-inventory` and
`runs/20261224T064338Z-build-inventory-postreboot`.

### LAB-04 — Repeatability

Run `--counts` 10 times with no device changes; stable counts, no framing
errors or unresolved warnings.

The last stage of `lab/build-inventory.ps1` already does this and fails unless
all 10 output lines are identical; all `[1]`..`[10] rc=0` lines are in the run's
`stdout.txt`. A standalone loop is also fine:

```sh
./vmctl exec --vm work -- powershell.exe -NoProfile -Command \
  "1..10 | ForEach-Object { & 'C:\ProgramData\hwidlab\inventory.exe' --counts }"
```

Expected: ten identical lines `{"source":"windows","counts":{"system":1,"board":0,"chassis":1,"memoryDevice":1},"endMarker":true,"trailingBytes":0}`.
Evidence: `runs/20261224T064535Z-build-inventory-work` (`[1]`..`[10]` in
`stdout.txt`).

### LAB-05 — Restart

Capture health and counts before and after each of 3 restarts; same expected
security state and counts.

```sh
# before: ./vmctl health ; ./vmctl exec --vm work -- powershell.exe -NoProfile -Command "& 'C:\ProgramData\hwidlab\inventory.exe' --counts"
# reboot (cmd.exe returns when the connection drops; timeout is expected):
./vmctl exec --vm work --timeout 20 -- cmd.exe /c "shutdown /r /t 0 /f"
# wait for agent and a new LastBootUpTime (already-running start just waits for agent):
./vmctl start --vm work --timeout 300
./vmctl health
./vmctl exec --vm work -- powershell.exe -NoProfile -Command "& 'C:\ProgramData\hwidlab\inventory.exe' --counts"
./vmctl exec --vm work -- bcdedit.exe /enum "{current}"
```

Repeat 3×. Expected after each reboot: new `os.lastBootUTC`,
`SecureBoot=false` (default profile), `testsigning Yes`, VBS 0, same counts
line. Evidence: `runs/20261224T064608Z-lab05-restart` (`summary.txt`,
`meta.json`); child runs `064615Z-health` + `064616Z-exec-powershell`,
`064645Z-health` + `064647Z-exec-powershell` + `064648Z-exec-bcdedit`,
`064720Z-health` + `064722Z-exec-powershell` + `064723Z-exec-bcdedit`,
`064754Z-health` + `064756Z-exec-powershell` + `064757Z-exec-bcdedit`. Boot
times 06:44:22 → 06:46:27 → 06:47:01 → 06:47:36 UTC, all verdicts OK.

### LAB-06 — Cold boot

Full shutdown and power-on ×3, capturing health and counts. Stable fields, no
recovery prompt.

```sh
./vmctl exec --vm work --timeout 20 -- shutdown.exe /s /t 0
# poll until stopped (no qemu-ga needed):
/Applications/UTM.app/Contents/MacOS/utmctl list     # or ./vmctl status --vm work
./vmctl start --vm work --timeout 300
./vmctl health
./vmctl exec --vm work -- powershell.exe -NoProfile -Command "& 'C:\ProgramData\hwidlab\inventory.exe' --counts"
./vmctl exec --vm work -- bcdedit.exe /enum "{current}"
```

Repeat 3×. Do **not** use `./vmctl stop --vm work --request`: it does not shut
this Windows guest down (sits started; escalates to kill after 30 s), and
repeated hard `--kill` boots trigger Windows Automatic Repair (WinRE has no
qemu-ga → `vmctl start` times out until `./vmctl reset`). Expected: clean boot
each time, health matches baseline, test signing still enabled, counts stable,
no recovery prompt. Evidence: `runs/20261224T065709Z-lab06-coldboot`
(`summary.txt`, `meta.json`); boot times 06:57:26, 06:57:59, 06:58:33 UTC,
start 13.5–15.9 s, all OK. Notes: an earlier attempt using repeated
`./vmctl stop --vm work --kill` triggered Windows Automatic Repair (WinRE, no
qemu-ga) on the second kill and had to be recovered with `./vmctl reset`;
child runs `064835Z-health`, `064837Z-exec-powershell`, `064837Z-exec-bcdedit`
and reset `065608Z-reset-work` are recorded in the LAB-06 summary.

### LAB-07 — Independent firmware view

Compare trusted shell counts with Windows counts. Blocked until a UEFI shell /
our UEFI app can run in the work VM (Phase 3); any discrepancy must be explained
or marked `Partial`.

### LAB-08 — Absent vendor hardware

Check inventory coverage without physical peripherals; absence recorded as
unavailable and no invented data.

```sh
./vmctl capture-baseline --out runs/baseline-absent-hardware.json
./vmctl exec --vm work -- powershell.exe -NoProfile -Command \
  "& 'C:\ProgramData\hwidlab\inventory.exe' --counts; Get-CimInstance Win32_BaseBoard | Select Manufacturer,Product,SerialNumber; (Get-CimInstance Win32_VideoController).Name; (Get-CimInstance Win32_PhysicalMemory | Select DeviceLocator,Manufacturer,PartNumber,SerialNumber)"
```

Observed on QEMU/OVMF (2026-12-24): raw SMBIOS counts `system:1, board:0,
chassis:1, memoryDevice:1`; `Win32_BaseBoard` manufacturer/product/serial/
version all null (no Type 2 record); one `DIMM 0` module, manufacturer `QEMU`,
capacity 6 GiB, part/serial null; GPU `Red Hat VirtIO GPU DOD controller`
(videoProcessor `QEMU VIRTIO GPU`); NIC `Red Hat VirtIO Ethernet Adapter`,
MAC `52-54-00-0D-D0-DB`; disk `QEMU NVMe Ctrl`; monitors list empty; CPU
`virt-10.0` (QEMU), ProcessorId all zeros. Every identifier is virtual QEMU
data; absent classes are empty/null, not invented. Mark `Partial` — this cannot
be concluded for real hardware. Evidence:
`runs/20261224T064535Z-build-inventory-work`,
`runs/20261224T064506Z-capture-baseline` (`runs/baseline-work.json`), and
`runs/20261224T070203Z-capture-baseline` (`runs/baseline-rollback-after.json`).

### LAB-09..LAB-12 — Driver lab and crash analysis

`LAB-09` PnP/IO 20 cycles, `LAB-10` unload evidence, `LAB-11` targeted Driver
Verifier, `LAB-12` dump readiness with matching symbols.

Blocked until Phase 4 (ARM64 KMDF driver + user-mode loader + dump analysis
tooling). The toolchain (WDK 26100, `wdm.h`/`Wdf.h`, test signing) is now in
place in the base; the remaining blocker is the driver work itself. Use
`./vmctl reset` between cycles; pull `C:\Windows\Minidump\*.dmp` and
`C:\Windows\MEMORY.DMP` with `./vmctl pull` before resetting after a bug check.
Guest `dumpMode=3` already set.

### LAB-13 / LAB-14 — Native x64 regression

Blocked until an x64 target exists (mini-PC or cloud VM). Record exact
firmware, OS revision, device and driver for every row. (The guest toolchain
already includes x64 build tools, but the VM cannot load x64 kernel drivers.)

### LAB-15 — Rollback

At end of a series: preserve artifacts, then restore baseline.

```sh
./vmctl capture-baseline --out runs/before.json
# scratch dirty markers (disposable clone only):
./vmctl exec --vm work -- reg.exe add "HKLM\SOFTWARE\Microsoft\Cryptography" /v MachineGuid /t REG_SZ /d aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee /f
./vmctl exec --vm work -- reg.exe add "HKLM\SOFTWARE\HwidLabRollback" /v Marker /t REG_SZ /d dirty /f
./vmctl exec --vm work -- cmd.exe /c "echo dirty> C:\ProgramData\hwidlab\rollback-marker.txt"
./vmctl capture-baseline --out runs/dirty.json
./vmctl diff-baseline runs/before.json runs/dirty.json    # registry.value.machineGuid changed
./vmctl logs --last 5                                     # note evidence dirs to keep
./vmctl reset
./vmctl health --out runs/baseline-health.json
./vmctl capture-baseline --out runs/after.json
./vmctl diff-baseline runs/before.json runs/after.json    # only computer.value.systemUuid (new clone UUID)
./vmctl exec --vm work -- reg.exe query "HKLM\SOFTWARE\HwidLabRollback" /v Marker   # rc=1: absent
./vmctl prune --keep 40 --yes                             # keep evidence for matrix rows
```

Expected: reset discards the dirty clone; MachineGuid and all other
registry/volume/disk/network/SMBIOS-vendor identifiers match the pre-dirty
baseline again; only the reset-assigned SMBIOS Type 1 UUID differs
(`--include-volatile` additionally shows the ARP cache, `utc` and
`os.value.lastBootUTC`). Evidence: `runs/20261224T070038Z-lab15-rollback`
(`summary.txt`, copied baseline JSONs), reset run
`runs/20261224T070057Z-reset-work`, capture runs `070047Z`, `070056Z`,
`070203Z`.

## Quick smoke suite (≈2 min)

```sh
./vmctl reset && ./vmctl health && ./vmctl exec -- cmd.exe /c ver \
  && ./vmctl exec -- powershell.exe -NoProfile -Command \
     "try { Confirm-SecureBootUEFI } catch { \$_.Exception.Message }" \
  && ./vmctl exec -- bcdedit.exe /enum "{current}" | grep -i testsigning \
  && ./vmctl run-ps --vm work --timeout 600 --label build-inventory lab/build-inventory.ps1 | tail -1
```
