# Test plan and matrix execution guide

Tracking sheet: `lab/TestMatrix.csv` (columns `Case,Scope,Check,Repetitions,
Procedure,Expected,Result,Run UTC,Target label,OS build and revision,
Architecture,Firmware and devices,Security state,Tool build,Actual,Evidence
path,Notes`). Keep the header. Update only result columns.

## Test environments

The default target is `HWID Lab Work` (Windows 11 ARM64). The dedicated
Windows 11 x64 laptop linked through T3 Code provides physical hardware
coverage. Only the work VM is disposable. The `vmctl` procedures below apply
to the VM, including all reset and crash recovery steps.

Label laptop evidence `Dedicated x64 laptop` and record its actual OS build,
firmware, devices, security state and tool version. Keep raw identifiers out
of the matrix. Preserve the ARM64 results when recording laptop observations.

## Grading

| Result | Meaning |
|---|---|
| `Pass` | Expected outcome is repeatable on the named target and supported by linked evidence. |
| `Partial` | Evidence covers only part of the case, such as virtual devices where physical coverage is required. |
| `Fail` | Observed behavior contradicts expected, or bug check / hang / data lost. |
| `Blocked` | Cannot run yet (missing toolchain, driver, dump, x64 target…). |
| `Not run` | Planned, untouched. |

For VM runs, record `Run UTC` (from `runs/<stamp>` name or `meta.json`),
target label (`HWID Lab Work`), OS build and
revision (from `runs/last-health.json`: `os.build` + `os.revision`),
`Architecture` (`ARM64`), `Firmware and devices` (QEMU virt / OVMF-ish secure
EDK2 / vTPM / NVMe / virtio-net), `Security state` (SecureBoot false/true,
testsigning, VBS 0), `Tool build` (commit + script name), `Actual`, and
`Evidence path` (`runs/<stamp>-<label>/`).

## Evidence checklist for VM runs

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
  when deliberately testing ARP entries;
- `network.value[*].ifIndex` — Windows reassigns interface indices at boot
  (observed on the real laptop: Wi-Fi 4→7, Ethernet 7→10, Bluetooth 11→17
  while adapter name, GUID, MAC, IPv4 and status stayed identical). Use
  `--include-volatile` to see it.

Phase 2 identifier probes (`registry.telemetryMachineId` and
`volumeBootSectors.value[*].serial64`) are part of the default diff, as are the
other registry/volume paths.

`computer.value.systemUuid` is **not** ignored: QEMU exposes the UTM VM UUID
(`Information.UUID` in `config.plist`) as the SMBIOS Type 1 System UUID. It is
stable within one clone but a fresh `vmctl reset`/clone gets a new UUID, so
after a reset expect exactly that one difference against a baseline from the
previous clone; every other identifier path must match.

## Running the cases

Reset the work VM before each VM series unless the case says otherwise.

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

**Pass — QEMU/OVMF work VM and HP OMEN laptop (Phase 3, 2026-12-25).** Our own
UEFI application (`lab/uefi/SmbiosUefi.c`) runs as a firmware boot application
before Windows and reads the same firmware SMBIOS table Windows uses.

- **VM (probe boot):** `selected_source=smbios3`, `parse rc=0`, `table_before
  total=9 end=0x0178` (Types 0, 1, 3, 4, 16, 17, 19, 32, 127; inventory
  `system=1 board=0 chassis=1 memoryDevice=1`). Its 376-byte raw structure table
  is byte-identical to Windows' `GetSystemFirmwareTable('RSMB')` payload
  (384 B with the 8-byte header), `mssmbios\Data\SMBiosData` is 384 B, and
  `inventory.exe --counts` reports the same counts with the end marker and no
  trailing bytes. `board=0` is explained by QEMU/OVMF having no SMBIOS Type 2
  baseboard record (`Win32_BaseBoard` fields all null, so `LAB-08` stays
  `Partial` for the absent vendor hardware).
- **HP OMEN laptop (AMI BIOS F.09, SMBIOS 3.2; probe2 boot):** the firmware
  exposes both a SMBIOS3 entry point (len `0x18`, table `0x5F1B8000`, max size
  `0x0D95`) and a SMBIOS 2.x entry point (len `0x1F`, 51 structures); the app
  reports `selected_source=smbios3`, `parse rc=0`, `table_before total=51
  end=0x0D95` (51 structures, 3477 bytes; inventory `system=1 board=1
  chassis=1 memoryDevice=2` because SMBIOS lists the empty DIMM slot). Its
  3477-byte raw-before table is byte-identical to Windows' `RSMB` payload
  (3485 B with header) and `mssmbios\Data\SMBiosData` is 3485 B. The first
  probe on the laptop failed to parse (`rc=-7`, a 72-char Type 41 string and a
  16-string record) — see the laptop section below.
- **Scope:** QEMU/OVMF and this one HP OMEN / AMI firmware. Other OEM firmware
  quirks, other SMBIOS 2.x implementations and live anti-cheat detection are
  untested. Evidence: the Phase 3 VM series and `runs/realhw/phase3/`
  (`p3-probe2-*`, `p3-patch2-*`, `p3-auto2-*`).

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

Minimal non-PnP KMDF sample driver (`lab/driver/HwidEcho.c`, built by
`lab/driver/build-hwidecho.ps1`): a control device `\Device\HwidEcho`
(`\\.\HwidEcho`) with two METHOD_BUFFERED IOCTLs — `0x00222000` PING returns
`{ABI 1, driver version 0x00010000, magic 0x4F444957, request count}` and
`0x00222004` ECHO copies the input buffer to the output buffer. Signed by
`lab/driver/sign-hwidecho.ps1` with a local self-signed code-signing cert
(`CN=HWID Lab Test Signing`, trusted in `LocalMachine\Root`) — test signing
mode accepts it with Secure Boot off. `lab/driver/hwidecho-test.ps1` installs
the kernel service, starts it, runs PING+ECHO, stops it, verifies the device is
gone (open fails error 2) and deletes the service; `-Action cycles -Cycles N`
repeats start/PING/stop/PING.

Status 2026-12-25:
- **Build:** ARM64 in the VM (`HwidEcho.sys` 11264 B) and x64 cross-build in
  the VM (`HwidEcho-x64.sys` 11776 B); the x64 binary was signed and run on
  the laptop (which also has SDK + WDK 26100 installed).
- **VM ARM64:** smoke `SMOKE_OK=True` (`ping_ok`, `echo_ok`, stop, device gone,
  delete); cycles 20/20 (`cycles_pass=20 cycles_fail=0`).
- **Laptop x64:** smoke `SMOKE_OK=True` (`install_rc=0`, `start_rc=0`,
  `ping_ok=True`, `echo_ok=True`, `stop_rc=0`, `open_after_stop_failed=True`,
  `delete_rc=0`).
- **Driver Verifier (VM):** `verifier /standard /driver HwidEcho.sys`, reboot,
  smoke OK + cycles 10/10, no bug check; `verifier /reset` + reboot →
  `Verifier Flags: 0x00000000` (session cleared on next boot).
- **LAB-09 Partial:** 20 start/stop cycles and PING/ECHO succeeded; the sample
  is a non-PnP control-device driver, so PnP add/remove is not exercised.
- **LAB-10 Partial:** unload evidenced by `sc stop` rc=0 → service Stopped and
  the device symlink gone; no ETW/kernel trace captured.
- **LAB-11 Pass:** targeted standard Verifier run above (no bug check or
  violation; next boot cleared).
- **LAB-12 Blocked:** no crash dump exists and no WinDbg/symbol session has
  been opened yet (`dumpMode=3` is enabled; pull `C:\Windows\Minidump\*.dmp`
  and `C:\Windows\MEMORY.DMP` with `./vmctl pull` before resetting after a bug
  check).

Evidence (VM): `runs/20261225T054115Z-build-hwidecho`,
`runs/20261225T054701Z-build-hwidecho-x64`, `runs/20261225T054323Z-sign-hwidecho`,
`runs/20261225T054421Z-hwidecho-smoke`, `runs/20261225T054510Z-hwidecho-cycles`,
`runs/20261225T054943Z-hwidecho-verifier-smoke`,
`runs/20261225T055017Z-hwidecho-verifier-cycles`. Laptop: driver files under
`C:\hwid-lab\lab\driver` and `C:\ProgramData\hwidlab\driver\HwidEcho.sys`,
test cert in `LocalMachine\My`/`Root`, transcript in the laptop thread; local
copies in `runs/realhw/phase3/` not applicable (driver smoke was reported as
tokens only).

Commands:

```sh
# build both arches in the VM
./vmctl push --vm work lab/driver/HwidEcho.c 'C:\ProgramData\hwidlab\driver\HwidEcho.c'
./vmctl run-ps --vm work --timeout 300 --label build-hwidecho lab/driver/build-hwidecho.ps1
./vmctl run-ps --vm work --timeout 300 --label build-hwidecho-x64 lab/driver/build-hwidecho.ps1 -- -Arch x64 -Out 'C:\ProgramData\hwidlab\driver\HwidEcho-x64.sys'
# sign the built driver with a local test cert (once), then smoke/cycles
./vmctl run-ps --vm work --timeout 120 --label sign-hwidecho lab/driver/sign-hwidecho.ps1
./vmctl run-ps --vm work --timeout 180 --label hwidecho-smoke lab/driver/hwidecho-test.ps1 -- -Action smoke
./vmctl run-ps --vm work --timeout 240 --label hwidecho-cycles lab/driver/hwidecho-test.ps1 -- -Action cycles -Cycles 20
# targeted Driver Verifier (reboot after enable and after reset)
./vmctl exec --vm work --timeout 60 -- cmd.exe /c "verifier /standard /driver HwidEcho.sys"
./vmctl exec --vm work --timeout 20 -- cmd.exe /c "shutdown /r /t 0 /f"; sleep 10; ./vmctl start --vm work --timeout 300
./vmctl run-ps --vm work --timeout 180 --label hwidecho-verifier-smoke lab/driver/hwidecho-test.ps1 -- -Action smoke
./vmctl run-ps --vm work --timeout 240 --label hwidecho-verifier-cycles lab/driver/hwidecho-test.ps1 -- -Action cycles -Cycles 10
./vmctl exec --vm work --timeout 60 -- cmd.exe /c "verifier /reset"
./vmctl exec --vm work --timeout 20 -- cmd.exe /c "shutdown /r /t 0 /f"; sleep 10; ./vmctl start --vm work --timeout 300
./vmctl exec --vm work --timeout 60 -- cmd.exe /c "verifier /querysettings"   # Verifier Flags: 0x00000000
```

Build notes (applies to the driver): WDF 1.17 headers live under
`Windows Kits\10\Include\wdf\kmdf\1.17`, libs under `Lib\wdf\kmdf\<arch>\1.17`;
link `/ENTRY:FxDriverEntry` with `WdfDriverEntry.lib WdfLdr.lib ntoskrnl.lib
wdmsec.lib` plus the kernel GS lib (`bufferoverflowfastfailk.lib` for arm64,
`BufferOverflowK.lib` for x64) because the WDF stub references
`__security_init_cookie`; keep intrinsics enabled (`/Oi`, do not pass `/Oi-`)
so `InterlockedIncrement` resolves on arm64; disable warning C4324 around
`<wdf.h>`; the `EVT_WDF_*` callbacks are declared by the macros, so define
them without `static`; `sc start` of an unsigned driver fails 577 even with
testsigning on — sign it and trust the cert in `LocalMachine\Root` first.
`Import-Certificate` to `LocalMachine\TrustedPublisher` can be denied in a
non-interactive session; `LocalMachine\Root` is sufficient for the driver to
load in testsigning mode (VM evidence). Guest `dumpMode=3` already set.

### LAB-13 / LAB-14 — Native x64 regression

The dedicated laptop is available. `LAB-13` requires the full native case set,
including the independent firmware check in `LAB-07`, which is still blocked.
`LAB-14` requires a repeatable native baseline and a Windows servicing cycle.
The Phase 2 x64 laptop validation (user-mode only, below) does not satisfy
either case.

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

## Phase 2 — user-mode identifier layer (`HwidCtl`)

`lab/HwidCtl.cpp` is our own C++17 user-mode tool (MSVC ARM64 `/W4 /WX /O2`,
links `ws2_32 iphlpapi bcrypt advapi32`) that journals, applies and restores
the identifiers reachable without kernel or firmware. Commands: `apply
[--seed TEXT] [--skip-registry] [--skip-volume] [--skip-arp]`, `restore`,
`status [--json]`, `selftest`, `version`, `help`. Exit codes: 0 ok, 1 failure,
2 usage, 3 journal conflict.

| Target | Where | When visible |
|---|---|---|
| MachineGuid | `HKLM\SOFTWARE\Microsoft\Cryptography\MachineGuid` | immediately |
| Hardware Profile GUID(s) | every existing `HwProfileGuid` under `HKLM\SYSTEM\CurrentControlSet\Control\IDConfigDB\Hardware Profiles\*` (currently `0001`; `0000` has none) | immediately |
| Telemetry MachineId | `HKLM\SOFTWARE\Microsoft\SQMClient\MachineId` | immediately |
| C: NTFS VBR serial | 8 bytes at offset `0x48` of `\\.\C:` (64-bit LE, full 512-byte write + flush) | raw VBR immediately; mounted `volumes.value[0].serialNumber` only after reboot |
| Gateway ARP neighbor | static `Permanent` entry mapping the default gateway to a spoofed locally administered MAC on the active interface | immediately, per-boot; reboot or `restore` clears it |

Values derive deterministically from `--seed TEXT` (SHA-256 with domain
separation `hwidlab/hwidctl/v1/`): lowercase UUIDv4 MachineGuid, `{lowercase}`
HwProfileGuid, `{UPPERCASE}` MachineId, 8-byte volume serial, `02:`-prefixed
unicast MAC. Without `--seed` a random 16-byte hex seed is generated and
printed.

The journal `C:\ProgramData\hwidlab\hwidctl-journal.tsv` is written atomically
and flushed before mutations (`# hwidctl journal v1`, `# seed <hex>`, typed
`reg`/`volume`/`arp` records with hex-encoded original data). `apply` refuses to
run while a journal exists (exit 3: run `restore` or `vmctl reset`). `restore`
undoes records in reverse order and removes the journal only on full success;
a failed `apply` rolls back in-process. `HWIDCTL_FAIL_AFTER=N` is a test hook
that fails after N applied steps (use N=3 or 4 to test rollback).

C: is BitLocker-encrypted on this image (XTS-AES 128, used-space only,
Protection Off, unlocked, no protectors). `\\.\C:` gives the decrypted NTFS
view (patched VBR serial survives reboot; `chkdsk` clean); `\\.\PhysicalDrive0`
shows FVE ciphertext and must never be used for the patch.

### Manual sequence

```sh
./vmctl reset
./vmctl health
./vmctl capture-baseline --out runs/before.json
./vmctl push --vm work lab/HwidCtl.cpp 'C:\ProgramData\hwidlab\HwidCtl.cpp'
./vmctl run-ps --vm work --timeout 600 --label build-hwidctl lab/build-hwidctl.ps1
./vmctl exec --vm work --timeout 120 -- 'C:\ProgramData\hwidlab\hwidctl.exe' apply --seed demo-1
./vmctl capture-baseline --out runs/applied.json
./vmctl diff-baseline runs/before.json runs/applied.json          # 3 registry + volumeBootSectors.value[0].serial64
./vmctl diff-baseline runs/before.json runs/applied.json --include-volatile   # + arp entry with spoofed MAC
./vmctl exec --vm work --timeout 120 -- 'C:\ProgramData\hwidlab\hwidctl.exe' status --json
# second apply while journal exists -> rc=3 "journal already exists"
./vmctl exec --vm work --timeout 120 -- 'C:\ProgramData\hwidlab\hwidctl.exe' apply --seed conflict
# reboot: in-guest shutdown /r /t 0 /f (expected nonzero) then ./vmctl start --vm work --timeout 300
./vmctl capture-baseline --out runs/rebooted.json
./vmctl diff-baseline runs/before.json runs/rebooted.json         # + volumes.value[0].serialNumber = 5 paths
./vmctl exec --vm work --timeout 120 -- 'C:\ProgramData\hwidlab\hwidctl.exe' restore
./vmctl capture-baseline --out runs/restored.json
./vmctl diff-baseline runs/before.json runs/restored.json         # only volumes.value[0].serialNumber (cached until reboot)
# reboot again
./vmctl capture-baseline --out runs/restored-rebooted.json
./vmctl diff-baseline runs/before.json runs/restored-rebooted.json   # no differences
./vmctl exec --vm work -- powershell.exe -NoProfile -Command "(Test-Connection 192.168.64.1 -Count 1 -Quiet)"
# failure injection (must fail rc=1, roll back from journal, leave baseline identical):
./vmctl exec --vm work --timeout 120 -- cmd.exe /c "set HWIDCTL_FAIL_AFTER=4&& C:\ProgramData\hwidlab\hwidctl.exe apply --seed fail4"
```

Expected outputs: apply prints one line per changed value, `journal: ... (5
record(s))`, `seed: <text>`, `apply ok`; failure injection prints `registry`/
`volume`/`arp` apply lines, then on stderr `apply failed: injected failure
after step 4 (HWIDCTL_FAIL_AFTER)`, `rolling back from journal ...`,
`rollback complete; journal removed`, `error: apply failed`, exit 1. After
`apply` the static ARP entry maps the gateway to the spoofed MAC and guest
network is down until `restore`/reboot; reboot clears the static entry, so the
gateway's real MAC returns and the network works. `restore` re-resolves the
gateway MAC (`SendARP`) immediately and prints `restore ok: 5 record(s) undone;
journal removed`.

### Repeatable full series (recommended evidence run)

```sh
./.conda/bin/python experiments/phase2_series.py      # ~8–10 min, writes runs/<stamp>-phase2-series/
```

It resets the work VM, runs health + before capture, pushes/builds/runs the
selftest, applies cycle 1, checks the conflict exit code, reboots, verifies the
5-path diff, restores, verifies the pre-reboot/rebooted diffs and gateway ping,
runs failure injection (`HWIDCTL_FAIL_AFTER=4`) and asserts zero diffs + clean
journal/status, applies cycle 2, reboots, then `vmctl reset` without restore and
asserts only `computer.value.systemUuid` differs and the journal/exe are gone.
`summary.txt` and `meta.json` record every step, child run dir and verdict.
Note: a fresh `vmctl reset` clone has no `hwidctl.exe` or journal; push and
build `HwidCtl.cpp` again after each reset.

### Real-hardware validation — dedicated x64 laptop (2026-12-24/25)

The user linked a dedicated Windows 11 x64 laptop through T3 Code.
`lab/laptop/phase2-realhw.ps1` wraps `HwidCtl.exe` and the read-only
`lab/capture-baseline.ps1` capture, writing local run directories
`C:\hwid-lab\runs\realhw\<stamp>-<label>\`; artifacts were transferred to the
Mac and are kept locally under `runs/realhw/` (gitignored; raw identifiers are
never committed). Laptop setup scripts: `lab/laptop/provision-laptop.ps1`,
`lab/laptop/install-autostart.ps1` (elevated `HwidLab-T3Code` logon task so
T3 Code returns after each reboot) and `lab/build-hwidctl.ps1 -Arch x64`.

Observed environment (`runs/realhw/baseline-clean.json`,
`runs/realhw/preflight.json`): HP OMEN by HP Laptop 15-dc0xxx, AMI BIOS F.09
(2019-06-11), i7-8750H, 16 GB RAM, NVIDIA GTX 1060 (32.0.15.8180), 256 GB
Samsung NVMe (C:) + 1 TB HGST HDD (D:) + recovery (E:), Intel Wi-Fi AC 9560
(192.168.1.87, gateway 192.168.1.254), Realtek Ethernet and Bluetooth PAN
(disconnected), TPM 2.0 ready, 1 monitor (AUO 23ED), 3 NTFS volumes.
Windows 11 Home 26200.9457 (25H2) x64; Secure Boot enabled; testsigning off;
VBS 0; BitLocker C: Off/FullyDecrypted; hypervisor not present; Defender
real-time protection on. All 18 baseline probes observed, none unknown. x64
`HwidCtl` build: 328192 bytes, `PASS: 46 checks`, `HwidCtl 1.0.0`.

Cycles (seeded runs; derived values are not reproduced here):

1. **ARP-only** (`realhw-arp-1`, `20261224T194302Z-arp-auto`): apply added a
   static `Permanent` gateway neighbor on the active interface (real MAC →
   spoofed locally administered MAC); default baseline diff 0 (volatile diff
   only the ARP entry). After a local wait the harness auto-restored: 1 record
   undone, journal removed, gateway ARP re-resolved to the real MAC, gateway
   ping True. Zero default diffs before/applied/restored.
2. **Injected-failure rollback** (`realhw-fail4`, `HwidCtl apply` with
   `HWIDCTL_FAIL_AFTER=4`; `20261224T194515Z-failinject`,
   `20261224T194545Z-failinject`): inner exit code 1, "injected failure after
   step 4", "rollback complete; journal removed", harness step ok. Default
   diff after rollback 0; status identical to clean.
3. **Registry + volume, no ARP** (`realhw-noarp-1`): apply wrote 3 registry
   values + C: VBR serial (journal 4 records); second apply exited 3 ("journal
   already exists"). Pre-reboot default diff 4 paths
   (`registry.value.hardwareProfileGuid`, `registry.value.machineGuid`,
   `registry.value.telemetryMachineId`,
   `volumeBootSectors.value[0].serial64`). Reboot 1: journal + 4 records
   persisted, mounted serial refreshed to the VBR low 32 bits, registry
   persisted, default diff 5 paths (adds `volumes.value[0].serialNumber`).
   Restore: "restore ok: 4 record(s) undone; journal removed"; pre-reboot-2
   default diff only `volumes.value[0].serialNumber` (cached). Reboot 2:
   default diff vs clean 0 (volatile only `utc`, `os.value.lastBootUTC`, the
   ARP cache and 3 `network.value[*].ifIndex`); status equals clean except
   volatile `arp.interfaceIndex` (4→7); journal absent; gateway ping True.
4. **Full layers: ARP + registry + volume** (`realhw-full-1`): apply wrote 5
   journal records including the static ARP spoof, captured the pre-reboot
   baseline and scheduled reboot 3 itself (15 s). Pre-reboot default diff 4
   paths (3 registry + `volumeBootSectors...serial64`; ARP is volatile).
   Reboot 3: journal 5 records/seed persisted, mounted serial matched the VBR
   low bits, default diff vs clean exactly the 5 identity paths; the static
   ARP entry was cleared by the reboot (real gateway MAC back, ARP static
   False). Restore: `restore ok: 5 record(s) undone; journal removed` (the
   already-cleared static ARP entry was handled); baseline after restore
   differed from clean only by the cached mounted serial. Reboot 4: final
   baseline vs clean default diff 0 (volatile only `utc`,
   `os.value.lastBootUTC`, ARP cache, 3 `network.value[*].ifIndex`); final
   status matches clean except volatile `arp.interfaceIndex`; journal absent;
   gateway ping True.

`LAB-20` (reset without restore) is VM-only: the laptop is persistent and has
no `vmctl reset`; full restoration was verified through the journal instead.

**Windows Defender finding:** the unsigned x64 `hwidctl.exe` was detected by
Defender's behavior heuristic after the full-cycle restore (events 1116/1117,
threat `Behavior:Win32/Persistence.A!ml`, severity Severe, threat ID
2147737394; detection 2026-12-25T00:26:59Z, remediation 00:27:14Z on
`C:\ProgramData\hwidlab\hwidctl.exe`). The next status step could not launch
`hwidctl.exe` (rc 2); registry, volume and ARP state had already been restored
and the journal removed. With user approval, `C:\ProgramData\hwidlab` was
added to Defender exclusions (`Add-MpPreference -ExclusionPath`), the binary
was rebuilt from source (`PASS: 46 checks`, 328192 bytes), and the status
retry passed; Defender recorded no further detection. Real deployment must
expect AV/anti-cheat reaction to an unsigned binary that writes
persistence-like registry values and the VBR.

Evidence (local, gitignored): `runs/realhw/` — `preflight.json`,
`baseline-clean.json`, `status-clean.json`, `arp-*`, `failinject-*`,
`noarp-*`, `full-*`, `status-full-*`, `build-hwidctl-x64.log`,
`rebuild-hwidctl-x64.log`, transcripts and step results. Matrix: second rows
for `LAB-16`..`LAB-19` with target `Dedicated x64 laptop`.

## Phase 3 — UEFI / SMBIOS layer (`SmbiosUefi`)

`lab/uefi/SmbiosUefi.c` is our own freestanding UEFI application (no EDK2, no
CRT; MSVC `/GS- /W4 /WX /Zl` compile, linked `/SUBSYSTEM:EFI_APPLICATION
/ENTRY:UefiMain /NODEFAULTLIB /FIXED:NO`). `lab/uefi/build-smbios.ps1` builds it
in the work guest for ARM64 (default `C:\ProgramData\hwidlab\uefi\smbios.efi`)
and for x64 (`-Arch x64 -Out ...\smbios-x64.efi`; the x64 image is a cross-build
check only so far and has not been booted on the laptop). Push the source to
`C:\ProgramData\hwidlab\uefi\smbios.c` before building.

| File | Purpose |
|---|---|
| `lab/uefi/SmbiosUefi.c` | the app: probe / copy / patch modes, report + raw tables on the ESP, chainload Windows |
| `lab/uefi/build-smbios.ps1` | in-guest MSVC build (`-Arch arm64\|x64`, `-Src`, `-Out`) |
| `lab/uefi/stage-smbios.ps1` | stage `smbios.efi` + config on the ESP, create/reuse the one-shot firmware entry (`-Mode`, `-Seed`, `-Fields`, `-Chain skip`) |
| `lab/uefi/collect-smbios.ps1` | copy report/config/raw tables from the ESP to `C:\ProgramData\hwidlab\uefi\out\` and print them |
| `lab/uefi/dump-windows-smbios.ps1` | write Windows' `GetSystemFirmwareTable('RSMB')` view to `...\uefi\out\windows-smbios-raw.bin` |
| `lab/laptop/phase3-realhw.ps1` | laptop harness: `status`, `baseline`, `stage` (copy x64 image, call `stage-smbios.ps1`, verify, optional reboot), `bootorder` (`-Move first\|ours-then-bootmgr\|after-bootmgr`), `collect` (ESP outputs, Windows dump, baseline, byte compares, uploads) |
| `experiments/phase3_series.py` | repeatable end-to-end series from `vmctl reset` |

### Execution model

- `stage-smbios.ps1` mounts the ESP (`mountvol S: /s`), copies
  `smbios.efi` to `S:\EFI\hwidlab\smbios.efi`, removes old reports/raw tables,
  writes `S:\EFI\hwidlab\smbios-config.txt`, then reuses (or creates with
  `bcdedit /copy {bootmgr} /d "HWID Lab UEFI SMBIOS"`) a firmware boot entry
  and sets `bcdedit /set {id} path \EFI\hwidlab\smbios.efi` on a new one. It
  arms the next boot with `bcdedit /set {fwbootmgr} bootsequence {id}`; the
  firmware consumes `bootsequence` and runs the app once.
- Returning from a custom firmware boot entry does **not** continue to Windows:
  the firmware idles and the guest agent never answers. The app therefore
  chainloads Windows itself with `LoadImage` + `StartImage` of
  `\EFI\Microsoft\Boot\bootmgfw.efi` on the same device, using a device path
  built from `LoadedImage->DeviceHandle`'s device path plus a FilePath node.
  A failure writes `smbios-chainload-failed.txt` to the ESP. Boot takes
  ~20–60 s from the firmware app to the agent (`reboot_and_wait` measured
  20.0–20.3 s in one VM series run, 54.6–59.5 s in the final run on a loaded
  host, 25–31 s in earlier manual runs).
- Config (`\EFI\hwidlab\smbios-config.txt`, `key=value` per line):
  `mode=probe|patch|copy`, `seed=<text>`, optional `fields=<decimal bitmask>`
  (`1` Type 1 strings, `2` Type 1 UUID, `4` Type 3 serial, `8` Type 17
  serial/part, `16` Type 2 serial; default `31`), optional `chain=skip`
  (diagnostic: write the report and return to firmware without chainloading).
  `copy` re-installs an unchanged relocated table (relocation self-test).
- Outputs on the ESP (`\EFI\hwidlab\`): `smbios-report.txt`,
  `smbios-raw-before.bin` (the firmware table), `smbios-raw-after.bin` (patch
  and copy modes; the rebuilt table), and `smbios-chainload-failed.txt` only on
  a chainload failure. `collect-smbios.ps1` copies them to
  `C:\ProgramData\hwidlab\uefi\out\` and prints `--- S:\EFI\hwidlab missing ---`
  when the directory is absent (fresh clone).

### Behaviour on QEMU/OVMF

- The only SMBIOS configuration table is SMBIOS 3.0
  (`F2FD1544-9794-4A2C-992E-E5BBCF20E394`); there is no SMBIOS 2.x `_SM_`
  table. The app parses both entry-point layouts, prefers SMBIOS3, and builds
  new SMBIOS3 and/or 2.1 entry points for whichever entries the firmware
  exposes (the 2.x path is compiled in but not exercised by this VM).
- The SMBIOS3 entry-point checksum covers the full 24-byte (`0x18`) structure,
  not just bytes 0–0x0F. The table has 9 structures (Types 0, 1, 3, 4, 16, 17,
  19, 32, 127) and is 376 bytes (`0x178`).
- Patch mode rewrites a copy of the table: Type 1 Serial Number, UUID, SKU
  Number, Family; Type 2 Serial Number (only if the firmware has a Type 2
  record); Type 3 Serial Number; Type 17 Serial Number and Part Number for
  every **populated** memory device (Type 17 Size at offset `0x0C` != 0;
  `Size == 0` empty slots are logged and counted as skipped, never indexed).
  It re-serialises, builds new entry point(s), allocates the new table + entry
  points with `EfiRuntimeServicesData` (`6`) via `AllocateMaxAddress` (`1`)
  below 4 GiB (`0xFFFE0000` on the VM, `0x5F1D1000` on the laptop;
  `low4g=1 memtype=runtime`) and replaces the configuration table with
  `InstallConfigurationTable`. On the first real-hardware run the rebuilt
  table shrank on the laptop (3477 → 3461 B) because the existing Type 1
  serial/SKU/family, baseboard, chassis and DIMM strings were replaced in place
  with shorter derived ones.
- Parser limits: up to 192 structures, 24 strings per structure and 255-byte
  strings. They were raised from 16 strings / 64 bytes after the HP OMEN table
  was rejected with `parse rc = -7` (Type 41 Wi-Fi adapter string of 72 chars
  and a Type 11 record with 16 strings); see the laptop section below.
- **Allocation gotcha:** the first attempt used `EfiLoaderData` (`2`). Windows
  reclaimed those pages before `mssmbios` read the table, so it was rejected:
  no `mssmbios\Data\SMBiosData` registry value, `GetSystemFirmwareTable('RSMB')`
  error 1450, and WMI fell back to ACPI IDs (`BOCHS_`/`BXPC____`). `copy` mode
  with the fixed runtime allocation was accepted, isolating the failure to the
  allocation rather than the table content (`runs/phase3/patch1/` is the
  failed-attempt evidence, `runs/phase3/patch2/` the fixed one).
- Derivation (same conventions as `HwidCtl.cpp`):
  `hash = SHA-256("hwidlab/smbios/v1/" + domain + ":" + seed)`; tokens take the
  first N hash bytes `& 31` over Crockford base32
  `0123456789ABCDEFGHJKMNPQRSTVWXYZ`; the UUID uses the first 16 hash bytes
  with RFC 4122 v4/variant bits in SMBIOS little-endian layout. Domains:
  `system-uuid`, `system-serial` (12), `system-sku` (`HLAB-` + 8),
  `system-family` (`HLAB-` + 8), `baseboard-serial` (12),
  `chassis-serial` (12), `memory-serial:<n>` (12), `memory-part:<n>` (`HLAB-`
  + 8).

Windows surfaces after a patch boot (VM seed `phase3-series-vm`, laptop seed
`phase3-laptop`):

| SMBIOS field | Windows surface | Baseline path | VM value | HP OMEN laptop value |
|---|---|---|---|---|
| Type 1 UUID | `Win32_ComputerSystemProduct.UUID` | `computer.value.systemUuid` | `F8183664-5948-452C-A960-98402B9A18A6` | `FB945E18-64D7-40AF-A263-37A4C9D3BBC8` |
| Type 1 Serial | `Win32_ComputerSystemProduct.IdentifyingNumber`, `Win32_BIOS.SerialNumber` | `computer.value.identifyingNumber`, `computer.value.biosSerial` | `KDEWZ5N8DNG9` | `Q765HPSHC0C7` |
| Type 1 SKU | `Win32_ComputerSystem.SystemSKUNumber` (not `Win32_ComputerSystemProduct.SKUNumber`, which stays empty on both machines) | `computer.value.systemSkuNumber` | `HLAB-ZH73EMK1` | `HLAB-H3QP5KP9` |
| Type 1 Family | `Win32_ComputerSystem.SystemFamily` | `computer.value.systemFamily` | `HLAB-FYPP3EVA` | `HLAB-0X0CJWVC` |
| Type 2 Serial | `Win32_BaseBoard.SerialNumber` | `baseboard.value.serialNumber` | — (no Type 2 in OVMF) | `R2WQVR7WNCHG` |
| Type 3 Serial | `Win32_SystemEnclosure.SerialNumber` | `chassis.value.serialNumber` | `GBZNJM8C4X74` | `KK07WYV49NC6` |
| Type 17 Serial | `Win32_PhysicalMemory.SerialNumber` | `memoryModules.value[0].serialNumber` | `FKHJMSX8PZ3Z` | `ABRF49Z4PDDQ` |
| Type 17 Part Number | `Win32_PhysicalMemory.PartNumber` | `memoryModules.value[0].partNumber` | `HLAB-G42N082X` | `HLAB-FFA2FTQ7` |

- QEMU/OVMF has no Type 2 baseboard record, so the VM report says
  `patch_summary: dimms=1 applied=7 skipped=1`; the derived `baseboard-serial`
  (`XSH019QCNKYS`) is not written and `Win32_BaseBoard` stays all-null. The
  default `fields` mask is `0x1F` (31) so the Type 2 serial is patched by
  default when present: the laptop report says `dimms=1 applied=8 skipped=1`
  (the one skipped item is its empty Type 17 slot) and its baseline diff has
  9 paths (adds `baseboard.value.serialNumber`). `Win32_ComputerSystemProduct.SKUNumber`
  is not the SKU surface; `lab/capture-baseline.ps1` was extended with
  `computer.value.systemSkuNumber` and the `chassis` probe (`manufacturer`,
  `serialNumber`, `version`, `smbiosAssetTag`).
- Windows' raw view after the VM patch: `GetSystemFirmwareTable('RSMB')` =
  8-byte `RawSMBIOSData` header (`used20=0`, major 3, minor 0, length `0x1C9`)
  + a 457-byte table byte-identical to the app's `smbios-raw-after.bin` (465
  bytes total); `mssmbios\Data\SMBiosData` is 465 bytes. On the laptop:
  3469 bytes total (`0xD85` payload == `raw-after`), `SMBiosData` 3469 bytes.
- The change is volatile: the original table lives in firmware memory and a
  normal reboot restores it (VM: `GetSystemFirmwareTable` 384 bytes,
  `SMBiosData` 384 bytes, baseline diff zero; laptop: raw 3485 bytes, payload
  3477, baseline diff zero). No journal is needed; `vmctl reset` discards
  anything staged.
- Recovery: if the app returns without chainloading (or the chainload fails),
  the firmware idles with the guest agent unreachable. The one-shot
  `bootsequence` has already been consumed, so `./vmctl stop --vm work --kill`
  followed by `./vmctl start --vm work --timeout 300` boots Windows directly
  without a reset. If Windows itself fails to boot (e.g. repeated hard kills
  trigger WinRE), `./vmctl reset` is the recovery; the ESP/BCD/NVRAM are then
  re-cloned from base. On the laptop `{bootmgr}` stays in the firmware
  `displayorder` right after our entry as the fallback (F9 boot menu also
  lists Windows Boot Manager).

### Repeatable full series (recommended evidence run)

```sh
./.conda/bin/python experiments/phase3_series.py    # ~10 min, writes runs/<stamp>-phase3-series/
```

It starts with `vmctl reset` (base must be stopped), health + before baseline,
pushes `lab/uefi/SmbiosUefi.c` and builds ARM64 (staged) + x64 (cross-build);
then: probe boot (stage → reboot → collect → Windows raw dump → counts →
capture; asserts report, byte-identical raw table, `mssmbios` size, zero
baseline diffs) → patch boot (stage `mode=patch` → reboot → collect → dump →
capture; asserts report, raw-after == Windows table, exact 8-path baseline diff
with Python-re-derived values, counts unchanged) → normal reboot (original raw
table, `mssmbios` size, zero diffs) → recovery drill (`mode=probe` +
`chain=skip`: 6 agent polls unanswered while the VM stays `started`, then
`stop --kill` + `start`, report shows `chain=skip`, `bootsequence` gone,
original SMBIOS visible, zero diffs) → final `vmctl reset` (fresh clone differs
from the first only in `computer.value.systemUuid`; no `HWID Lab UEFI` firmware
entries; ESP `\EFI\hwidlab` missing; `C:\ProgramData\hwidlab\uefi` gone).
`summary.txt`, `meta.json`, `baselines/*.json` and the pulled
`artifacts/{probe,patch,revert,drill}/` report/raw/config files live in the
series run directory; child runs are listed in `meta.json`.

Green series (VM, final source, default mask `0x1F`):
`runs/20261225T050123Z-phase3-series/` (`summary.txt`, `meta.json`,
`baselines/`, `artifacts/{probe,patch,revert,drill}/`; exit 0, verdict OK,
1110.8 s; ARM64 `smbios.efi` 30720 B, x64 26624 B; probe report `fields=0x1F`,
patch `applied=7 skipped=1`, 8-path diff; probe/patch/revert `reboot_and_wait`
59.3 / 59.5 / 54.6 s on a loaded host). Earlier green runs
`runs/20261225T030720Z-phase3-series` and `041543Z-phase3-series` predate the
default-mask change. Manual evidence used while developing the app is kept in
`runs/phase3/` (`probe1/`, `patch2/`, `chainskip/`, raw dumps).

### Real-hardware validation — dedicated x64 laptop (HP OMEN 15-dc0xxx, AMI BIOS F.09, 2026-12-25)

The laptop (Windows 11 Home 26200.9457 x64, i7-8750H, 16 GB in one populated
DIMM of a 2-slot SMBIOS table, 256 GB NVMe + 1 TB HDD, Secure Boot initially
on, BitLocker off) has no `git` binary and no `vmctl`; the only remote channel
is its T3 Code thread. With the user's explicit approval the user disabled
Secure Boot in the HP BIOS (reversible) and I enabled test signing from Windows
(`bcdedit /set testsigning on`, after `Confirm-SecureBootUEFI` reported
`False`); BitLocker C: reported `FullyDecrypted`. The Phase 3 sources were
delivered to `C:\hwid-lab` over a temporary LAN relay on the Mac
(`http://192.168.1.71:8765`, GET files / POST `/upload/<name>` with
`X-Hwid-Token`) and SHA-256 verified. `lab/laptop/phase3-realhw.ps1` runs the
steps locally (`status`, `baseline`, `stage`, `bootorder`, `collect`) and
prints only derived booleans/sizes/tokens; raw artifacts upload to
`runs/realhw/phase3/` (gitignored) for local diffing. No raw identifiers were
printed in prompts or reports.

1. **Build:** `lab/uefi/build-smbios.ps1 -Arch x64` → `smbios-x64.efi` 26624 B
   (`/GS- /W4 /WX /Zl`, `/SUBSYSTEM:EFI_APPLICATION`, no EDK2/CRT). The VM
   series builds the same source for ARM64 (30720 B).
2. **Probe boot 1 — parser finding:** the app ran, wrote its report and
   chainloaded Windows, but `parse rc = 18446744073709551609` (= `-7`, string
   longer than 64). The HP table's 51 structures include a 72-char Type 41
   string (`Intel Dual Band Wireless-AC 9560 802.11 AC 2x2 WiFi + BT 5 Combo
   Adapter`) and a Type 11 record with 16 strings. Fix: `STR_MAX` 64 → 255,
   `MAX_STRS` 16 → 24. Also, Type 17 indexing now counts only populated
   devices (`Size != 0`): the table has two Type 17 slots, one empty
   (`Size == 0`) and one 16 GB Micron DIMM (the only one `Win32_PhysicalMemory`
   lists).
3. **Probe boot 2:** `parse rc=0`, 51 structures, `raw-before` 3477 B ==
   Windows payload; probe-only, so no table was rebuilt. `report_on_esp=True`,
   `chainload_failed_marker=False`, baseline diff vs before = none.
4. **Patch boot 1 — two findings:** (a) the default `fields` mask was 15 and
   did not include the Type 2 baseboard bit (16) → `applied=7`; default is now
   `0x1F` (31). (b) The laptop battery ran flat during that boot, so Windows
   never started in it; the first collect after charging (a normal boot) still
   showed the original 3477-byte table even though the app had installed the
   rebuilt 3463-byte table (`install ... rc=0`). Lesson: keep the charger
   connected during staged boots.
5. **Patch boot 2 (`patch2`, seed `phase3-laptop`, `fields=0x1F`):** report
   `dimms=1 applied=8 skipped=1` (Type 1 serial/UUID/SKU/family, Type 2
   baseboard serial, Type 3 chassis serial, populated Type 17 serial+part;
   empty Type 17 slot skipped), rebuilt 3477 → 3461 B (`0xD85`) at
   `0x5F1D1000` (`low4g=1 memtype=runtime`), `install SMBIOS3_TABLE_GUID` and
   `install SMBIOS_TABLE_GUID` both rc 0 (SMBIOS3 EPS `0x5F1D3F80`, SMBIOS2 EPS
   `0x5F1D3FC0`, `nstruct=51`), `result=OK (patched table installed)`, Windows
   chained. Windows `GetSystemFirmwareTable('RSMB')` = 3469 B: header
   `00 03 02 00` + a 3461-byte payload **byte-identical to `raw-after`**;
   `mssmbios\Data\SMBiosData` 3469 B. Baseline diff vs before = exactly 9
   paths, all equal to the seed-derived values: `computer.value.systemUuid`,
   `computer.value.identifyingNumber`, `computer.value.biosSerial`,
   `computer.value.systemSkuNumber`, `computer.value.systemFamily`,
   `baseboard.value.serialNumber`, `chassis.value.serialNumber`,
   `memoryModules.value[0].serialNumber`, `memoryModules.value[0].partNumber`
   (values in the table above). `Win32_ComputerSystemProduct.SKUNumber` stays
   empty.
6. **Normal-reboot revert:** stale ESP outputs cleared; plain reboot
   (`bootsequence` already consumed, so the app did not run). Windows raw
   3485 B (`used20=0`, major 3, minor 2, length 3477), `mssmbios` 3485 B,
   baseline diff vs before = none. The 3477-byte payload differs from the
   probe2 dump in only 4 bytes (Type 4 CPU voltage/speed at offsets `0x869`,
   `0x86e`, `0x86f` and a Type 219 OEM field at `0xd1a`) — per-boot dynamic
   firmware values, not identifiers.
7. **Auto-every-boot:** `{fwbootmgr}` displayorder was set to `HWID Lab UEFI
   SMBIOS` first, `{bootmgr}` second, then the two HP firmware entries (4
   entries total). (A first helper version parsed only GUID-shaped tokens and
   dropped `{bootmgr}` from the list; Windows Boot Manager re-added itself on
   the next boot, the parser now accepts `{bootmgr}`, and
   `-Move ours-then-bootmgr` sets the order above.) After a plain reboot
   (`auto1`) the app ran automatically in patch mode: report OK,
   `applied=8 skipped=1`, rebuilt 3461 B, both EPS rc 0, Windows payload ==
   `raw-after` (3469 B total, `mssmbios` 3469 B), baseline diff = the same 9
   derived paths as `patch2`. A second reboot (`auto2`) repeated identically
   (`auto1` == `auto2` == `patch2` baselines; `raw-after` identical).
   `status`: `secureBoot=False`, `testsigning=Yes`, `bitlocker=FullyDecrypted`,
   `fw_hwid_entries=1`, `bootsequence_present=False`, `hwid_uefi_staged=True`.

**State left on the laptop after Phase 3:** Secure Boot disabled in BIOS (done
by the user), test signing on, firmware boot order = `HWID Lab UEFI SMBIOS`
(`\EFI\hwidlab\smbios.efi`, config `mode=patch`, `seed=phase3-laptop`) first,
Windows Boot Manager second, two HP entries after; the ESP `\EFI\hwidlab` holds
`smbios.efi` + `smbios-config.txt` plus the report/raw files of the latest
boot. Every laptop boot now patches SMBIOS (9 baseline paths, values in the
table above) before chainloading Windows. The real firmware is untouched: a
boot that skips the app (e.g. `-Move after-bootmgr` below) shows the original
table again.

**To stop/revert on the laptop:** from Windows run
`powershell -ExecutionPolicy Bypass -File C:\hwid-lab\lab\laptop\phase3-realhw.ps1 -Step bootorder -Move after-bootmgr`
(moves our entry right after Windows Boot Manager so the next boot is plain
Windows with the original firmware SMBIOS), or delete the `HWID Lab UEFI SMBIOS`
entry shown by `bcdedit /enum firmware` (`bcdedit /delete {id}`) and remove
`\EFI\hwidlab` from the ESP; re-enable Secure Boot in BIOS / clear testsigning
if desired. Nothing in BIOS flash was written.

**Not exercised on the laptop:** `chain=skip` recovery drill (VM-only; the
manual power-cycle path was already used after the battery died),
`vmctl reset` reset check (VM-only), and kernel-level identifiers (disk serial,
NIC MAC, GPU) which are Phase 4/5 work. Raw evidence:
`runs/realhw/phase3/p3-before-baseline-before.json`, `p3-probe2-*`,
`p3-patch2-*`, `p3-revert-*`, `p3-auto1-*`, `p3-auto2-*`.

### Manual commands

```sh
./vmctl reset
./vmctl push --vm work lab/uefi/SmbiosUefi.c 'C:\ProgramData\hwidlab\uefi\smbios.c'
./vmctl run-ps --vm work --timeout 300 --label build-smbios lab/uefi/build-smbios.ps1
./vmctl run-ps --vm work --timeout 300 --label build-smbios-x64 lab/uefi/build-smbios.ps1 -- -Arch x64 -Out 'C:\ProgramData\hwidlab\uefi\smbios-x64.efi'
./vmctl capture-baseline --out runs/p3-before.json
./vmctl run-ps --vm work --timeout 90 --label stage-probe lab/uefi/stage-smbios.ps1 -- -Mode probe -Seed phase3-lab07-vm
# reboot: in-guest shutdown /r /t 0 /f (exec is cut off), sleep ~8, then:
./vmctl start --vm work --timeout 300
./vmctl run-ps --vm work --timeout 90 --label collect-probe lab/uefi/collect-smbios.ps1
./vmctl run-ps --vm work --timeout 90 --label dump-windows lab/uefi/dump-windows-smbios.ps1
./vmctl capture-baseline --out runs/p3-probe.json
./vmctl diff-baseline runs/p3-before.json runs/p3-probe.json             # no differences

./vmctl run-ps --vm work --timeout 90 --label stage-patch lab/uefi/stage-smbios.ps1 -- -Mode patch -Seed phase3-lab07-vm
# reboot + start as above, then collect + dump:
./vmctl capture-baseline --out runs/p3-patched.json
./vmctl diff-baseline runs/p3-before.json runs/p3-patched.json           # the 8 paths in the table above

# recovery drill (chain=skip): app returns to firmware -> agent never answers
./vmctl run-ps --vm work --timeout 90 --label stage-drill lab/uefi/stage-smbios.ps1 -- -Mode probe -Seed phase3-lab07-vm -Chain skip
./vmctl exec --vm work --timeout 20 -- cmd.exe /c "shutdown /r /t 0 /f"; sleep 20
./vmctl exec --vm work --timeout 8 -- cmd.exe /c "echo AGENT_OK"         # fails: firmware idle
./vmctl stop --vm work --kill && ./vmctl start --vm work --timeout 300
./vmctl run-ps --vm work --timeout 90 --label collect-drill lab/uefi/collect-smbios.ps1  # report has chain=skip
./vmctl reset
```

Note: `./vmctl run-ps ... <script> -- <extra args>` needs the `--` before
script parameters (without it the CLI prints usage). `vmctl start --vm work`
after a reboot first waits for the agent, so no `sleep` is needed beyond the
initial shutdown wait.

### Scope and limits

- QEMU/OVMF (`virt` firmware) and the HP OMEN 15-dc0xxx (AMI BIOS F.09)
  are covered. The VM's table layout, Type 2 absence, SMBIOS3-only entry point
  and `0xFFFE0000` allocation are virtual-firmware behaviour; the HP table
  (51 structures, 3477 B, Type 2 present, mixed SMBIOS3 3.2 + SMBIOS 2.x entry
  points, empty DIMM slot, 72-char strings, per-boot dynamic Type 4/219 fields)
  exercised the real-firmware paths and drove the parser/patch fixes above.
  Other OEM firmware (Dell/Lenovo/other AMI versions), other SMBIOS 2.x
  implementations and live anti-cheat / service detection are untested. The
  `chain=skip` recovery drill was not run on the laptop (see above).
- The app patches SMBIOS only; ACPI tables, DMI/SMBIOS consumers that cache
  values earlier than `mssmbios`, and Windows activation/TPM measurements are
  out of scope here. Disk serials, NIC MAC, GPU and other kernel-level
  identifiers are Phase 4/5 work.

## Phase 4 — kernel identifier layer (`HwidDisk` disk-serial filter)

`lab/driver/HwidDisk.c` is a plain WDM **DiskDrive class upper filter**
(boot-start service `HwidDisk`; appended to
`HKLM\SYSTEM\CurrentControlSet\Control\Class\{4D36E967-E325-11CE-BFC1-08002BE10318}\UpperFilters`,
normally `partmgr,HwidDisk`). `lab/driver/install-hwiddisk.ps1`
(`install|uninstall|status`) copies `HwidDisk.sys` to
`C:\Windows\System32\drivers`, creates the service, writes
`HKLM\SYSTEM\CurrentControlSet\Services\HwidDisk\Parameters\Seed` (REG_SZ) and
edits `UpperFilters`; a reboot attaches (or detaches, after `uninstall`) the
filter from every disk. `lab/driver/build-hwiddisk.ps1 -Arch arm64|x64` builds
it with MSVC + WDK `km`/`shared` includes (`ntddstor.h` is in `shared`);
sign with `lab/driver/sign-hwidecho.ps1 -Sys C:\ProgramData\hwidlab\driver\HwidDisk.sys`
(same local test cert `CN=HWID Lab Test Signing`, trusted in
`LocalMachine\Root`).

What it does: in `IRP_MJ_DEVICE_CONTROL` it spots
`IOCTL_STORAGE_QUERY_PROPERTY` with `PropertyId == StorageDeviceProperty`
(`QueryType == PropertyStandardQuery`) and installs a completion routine; when
the lower disk stack completes it, it patches the response buffer
(`STORAGE_DEVICE_DESCRIPTOR.SerialNumberOffset` string) in place with a stable
token:

    hash  = SHA-256("hwidlab/disk/v1/" + seed + ":" + original_serial_trimmed)
    token = first 12 symbols of hash bytes & 31 over Crockford base32

`original_serial_trimmed` strips leading/trailing spaces from the descriptor
string; the token is written at the same offset, never past the original NUL.
Same disk → same token every boot (seed + original serial). All other
disk I/O passes through untouched (PnP/power pass-through, remove handling
detaches and deletes the filter).

Validated:

| Target | Seed | Changed baseline paths | Token(s) | Revert check |
|---|---|---|---|---|
| VM ARM64 (`HWID Lab Work`) | `phase4-disk-vm` | exactly 3: `disks[0].serialNumber`, `gpt[0].serialNumber`, `physicalDisks[0].serialNumber` | `Q939FXYXET5D` (Python re-derivation matches) | uninstall + reboot → serial back to original, baseline diff 0 |
| HP OMEN x64 laptop | `phase4-disk-laptop` | exactly 6: both disks × `disks.value[i].serialNumber`, `gpt.value[i].serialNumber`, `physicalDisks.value[i].serialNumber` | HGST HDD `6HQH5ASA72RF`, Samsung NVMe `N94TE828WKJ1` (Python re-derivation matches) | not run on the laptop (filter left active) |

On the laptop the `Windows` view after the filter is: `Win32_DiskDrive.SerialNumber`,
`Get-Disk | SerialNumber` and `Get-PhysicalDisk | SerialNumber` all equal the
derived token for that disk; `UniqueId`, model, firmware, size, PNPDeviceID and
all other baseline fields are unchanged. VM evidence:
`runs/phase4/vm-disk-before.json`, `vm-disk-after.json` (first attempt, garbage
seed — see below), `vm-disk-after2.json` (fixed, token `Q939FXYXET5D`),
`vm-disk-reverted.json`; laptop evidence:
`runs/realhw/phase3/p3-diskpatch-baseline-before.json`.

Notes and gotchas:

- Seed read: the first build used `RtlQueryRegistryValues(RTL_REGISTRY_SERVICES,
  L"HwidDisk\\Parameters", ...)` with `RTL_QUERY_REGISTRY_DIRECT` and no
  `DefaultLength`; the buffer was not filled and the driver hashed garbage
  (`TY1A72VXRWR3` instead of the expected `Q939FXYXET5D`). Fixed by using
  explicit `ZwOpenKey`/`ZwQueryValueKey` (`KEY_VALUE_PARTIAL_INFORMATION`,
  `REG_SZ` → ASCII). A temporary debug registry write (ANSI bytes written as
  `REG_SZ`) was used to find the input used; the debug values were removed and
  the leftover values deleted.
- Replacing a loaded filter build: the running driver file and service cannot
  be replaced in place. `install-hwiddisk.ps1 -Action uninstall` (removes it
  from `UpperFilters`, `sc delete` marks the service for deletion, deletes the
  `.sys` if unlocked), reboot, then build/sign/install the new build and reboot
  again (two reboots per iteration).
- `install-hwiddisk.ps1 -Action install` on an already-installed filter tries
  `sc delete` + `sc create`, which fails with "marked for deletion" until the
  next reboot — always uninstall + reboot before reinstalling.
- The filter attaches to the boot disk too; first boot after install can take
  noticeably longer (VM: ~60–90 s instead of ~30 s).
- Not covered yet: raw pass-through disk commands (`IOCTL_ATA_PASS_THROUGH`
  IDENTIFY DEVICE serial, `IOCTL_SCSI_PASS_THROUGH` INQUIRY VPD 0x80,
  `IOCTL_STORAGE_QUERY_PROPERTY` `StorageDeviceProtocolSpecificProperty` /
  NVMe Identify), `ProductId`/`VendorId` strings (model), memory DIMM data
  beyond SMBIOS, GPU.

### NIC MAC — `NetworkAddress` keyword + keyword exposure (Wi-Fi + Ethernet, Pass)

Implemented as `lab/mac-spoof.ps1` (`apply|revert|status`; laptop + VM tested):

- Derivation: `02` + first 5 bytes of `SHA-256("hwidlab/net/v1/" + seed + ":" +
  orig_mac_12hex_lower)`, uppercase 12 hex (locally administered unicast).
- The miniport applies the `NetworkAddress` REG_SZ value on the adapter's class
  key (`HKLM\SYSTEM\CurrentControlSet\Control\Class\{4d36e972-...}\<instance>`
  matched by `NetCfgInstanceId == {InterfaceGuid}`) at adapter init, after
  `Restart-NetAdapter`. The Realtek Ethernet driver already exposes the
  `Ndi\Params\NetworkAddress` keyword definition; the Intel Wi-Fi driver hides
  it and ignores `NetworkAddress` until that definition exists. `apply` creates
  `Ndi\Params\NetworkAddress` (`ParamDesc="Network Address"`, `default=<orig>`,
  `LimitText=12`, `Optional=1`, `type=edit`, `UpperCase=1`) when missing and
  records whether it created the subkey.
- Journal: `C:\ProgramData\hwidlab\mac-journal.json` — one entry per adapter
  (`guid,name,classKey,original,spoof,seed,createdParamKey,hadValue`); originals
  never leave the machine and console output prints only booleans/tokens.
  `apply` is idempotent (always re-derives from the journaled original, never
  from an already-spoofed MAC). `revert` deletes `NetworkAddress`, removes the
  parameter subkey only when the journal says we created it, and restarts the
  adapter.
- Laptop (seed `phase4-net-laptop`, 2026-12-26): Wi-Fi 2 (Intel AC 9560, the T3
  path) `02-F9-E1-A7-99-F1` = `02` + `sha256("hwidlab/net/v1/phase4-net-laptop:185680f81169")[:10]`;
  Ethernet 2 (Realtek, disconnected) `02-B7-CA-12-19-C2` =
  `02` + `sha256("hwidlab/net/v1/phase4-net-laptop:e4e74934997a")[:10]`.
  Baseline diff `p3-p4apply` vs `p3-diskpatch`: `network.value[0].mac` and
  `network.value[1].mac` changed, plus volatile IPv4 (Wi-Fi DHCP lease and
  Ethernet APIPA changed after the restart). Revert: `p3-p4revert` vs
  `p3-diskpatch` = 0 differences (both hardware MACs back, Wi-Fi param subkey
  removed). Wi-Fi restart drops a T3 session carried over Wi-Fi for ~10–20 s,
  so run `apply`/`revert` detached (`Start-Process powershell -File wrapper.ps1
  *> log`) and read the log after reconnect. Persists across reboots via the
  class-key value; Bluetooth PAN is untouched.
- Evidence: `runs/realhw/phase3/p3-p4apply-baseline-before.json`,
  `runs/realhw/phase3/p3-p4revert-baseline-before.json`,
  `runs/realhw/phase3/p3-p4mac-baseline-before.json` (intermediate manual
  attempts), `p3-diskpatch-baseline-before.json` (pre-MAC reference). Matrix:
  `LAB-28` (Pass, laptop).
- Distinct from LWF OID interception: `HwidNet` (LAB-29, VM-only negative
  result) registers and intercepts `OID_802_3_CURRENT_ADDRESS`/
  `OID_802_3_PERMANENT_ADDRESS` but `Get-NetAdapter` / IP Helper keep reporting
  the original MAC because NDIS caches the adapter MAC; it was uninstalled from
  the work VM and is not deployed. The `NetworkAddress` keyword changes the
  adapter MAC at the miniport, so every consumer sees the derived MAC.

### Disk identity v2/v5 — raw pass-through, model strings, UniqueId (Pass)

`lab/driver/HwidDisk.c` v5 (x64) extends the serial patch to every disk identity
surface, in place and deterministic: `StorageDeviceProperty` VendorId /
ProductId / ProductRevision merged with same-length field tokens; `UniqueId`
and `IdProperty` (`STORAGE_DEVICE_UNIQUE_IDENTIFIER` / `STORAGE_DEVICE_ID_DESCRIPTOR`
walks: binary NAA/EUI payloads derived byte-wise with the top nibble kept,
printable ASCII identifier runs same-length derived); NVMe Identify Controller
(protocol-specific property SN/MN/FR; unsupported err=1 on this Windows stack);
`IOCTL_SCSI_PASS_THROUGH(_DIRECT)` INQUIRY std/VPD 0x80 (serial token padded) /
VPD 0x83 (identifiers) — the DIRECT path locks an MDL over the user buffer and
never swaps the user pointer; `IOCTL_ATA_PASS_THROUGH(_DIRECT)` IDENTIFY DEVICE
serial/firmware/model in ATA byte order.

- VM (`LAB-30`): baseline diff vs `vm-disk-before.json` = 9 paths; probe
  `lab/disk-probe.ps1` confirms the patched responses; Driver Verifier
  `/standard /driver HwidDisk.sys` (flags 0x001209bb) 10/10 reboot cycles clean,
  then `verifier /reset` -> flags 0. Evidence `runs/phase4/vm-disk2-after.json`,
  `runs/phase4/vm-disk-verifier-cycles.log`.
- Laptop (`LAB-31`, x64 v5 signed on device, hot-swapped by renaming the loaded
  `HwidDisk.sys` and copying the signed image to the same path): 18 disk paths
  on 2 disks; raw probes `runs/realhw/phase3/p4-disk-probe{,-v3}.txt`,
  `p4-devid-probe*.txt`. Residual: Win32_DiskDrive `model`/`pnpDeviceId`
  unchanged; NVMe protocol-specific Identify unsupported (err=1).
- Matrix: `LAB-30` (VM), `LAB-31` (laptop Pass).

### User-mode v2 — all fixed NTFS volumes + GPU (Pass, laptop)

`HwidCtl` `LAB-32`: volume layer walks every fixed NTFS drive letter (C:, D:,
E:) and patches the 8-byte VBR serial at 0x48; GPU layer walks display-class PnP
instances under `Enum\PCI\*` (`ClassGUID {4d36e968-e325-11ce-bfc1-08002be10318}`)
and derives `DeviceDesc` + `Mfg` 12-char tokens (changes
`Win32_VideoController.Name` / `AdapterCompatibility` live; journaled). Laptop
diff vs `p4disk2` baseline = exactly 6 paths (gpu name + adapterCompatibility,
D:/E: `volumes[i].serialNumber`, D:/E: `volumeBootSectors[i].serial64`);
journal 8 records. Residual: GPU DriverVersion/DriverDate/VideoProcessor/
PNPDeviceID unchanged. Evidence `runs/realhw/phase3/p3-p4all-baseline-before.json`.

### Unified seed (Pass, laptop)

All layers share `laptop-master-20261226-d4c1e7a9`: ESP
`\EFI\hwidlab\smbios-config.txt` `seed=`, `Services\HwidDisk\Parameters\Seed`,
`hwidctl apply --seed <master> --skip-arp`, `mac-spoof.ps1 apply -Seed <master>`.
After reboot: `p3-p4unified-baseline-before.json` vs the clean baseline
`p3-before-baseline-before.json` = 44 fields = **40 spoofed identifier paths**
(9 SMBIOS, 3 registry, 6 volumes, 18 disk, 2 GPU, 2 MAC) + 2 volatile IPv4 +
2 unrelated Windows-update OS fields (26200/25H2 -> 26300/26H2). Matrix
`LAB-33`. Note the laptop took a Windows feature update during this session
(26200.9457 25H2 -> 26300.10251 26H2); that diff is environmental.

## Quick smoke suite (≈2 min)

```sh
./vmctl reset && ./vmctl health && ./vmctl exec -- cmd.exe /c ver \
  && ./vmctl exec -- powershell.exe -NoProfile -Command \
     "try { Confirm-SecureBootUEFI } catch { \$_.Exception.Message }" \
  && ./vmctl exec -- bcdedit.exe /enum "{current}" | grep -i testsigning \
  && ./vmctl run-ps --vm work --timeout 600 --label build-inventory lab/build-inventory.ps1 | tail -1
```
