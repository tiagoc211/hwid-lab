# AGENTS.md — autonomous agent manual for `hwid-lab`

You are working in `/Users/kas/dev/hwid-lab` (repo root; `$LAB`). Read this file
before doing anything. It is written for an autonomous coding agent (T3Code /
OpenCode) that develops and tests the lab **without a human in the loop**.

## 1. Mission and scope

- Build **our own** Windows HWID spoofer from scratch (C/C++/PowerShell/UEFI as
  appropriate). Do **not** download, copy or run prebuilt binaries, closed-source
  tools, or third-party "cleaner"/spoofer scripts.
- All experiments run in **disposable VMs controlled only through `./vmctl`**.
  Never change the macOS host outside `$LAB`, never use the host's real hardware
  identifiers as test data, never log into real accounts (games, anti-cheat,
  Microsoft, Steam, etc.) inside the guest.
- **ARM64 first**: the fast UTM VM is Windows 11 ARM64. It supports user-mode
  code, PowerShell/C#, UEFI experiments and ARM64 drivers. x64 kernel testing
  needs an x64 target (cloud VM / mini-PC / later) and is out of scope until the
  roadmap says otherwise.
- **Never** run scripts in the source VM. Only `HWID Lab Work` is a test bed.

## 2. Hard safety rules (never violate)

1. **The source VM `EyeLine Windows 11 QA` is read-only.** Never stop, start,
   clone over, delete or execute anything in it. `vmctl` refuses to mutate it;
   do not bypass `vmctl` with raw `utmctl`.
2. **`HWID Lab Base` is the pristine golden image.** Do not start it, push files
   into it, or edit its bundle. Only `vmctl reset` clones from it. If it is ever
   polluted, recreate it with `./vmctl clone-base --force --stop-source-briefly`
   (this briefly stops/restarts the source VM; only do it when truly needed and
   say so in your report).
3. **Only `HWID Lab Work` may be destroyed/modified.** `vmctl reset` deletes and
   rebuilds it from the base; that is the normal way to roll back.
4. **All host commands stay inside `$LAB`** (plus `/tmp` scratch). Do not install
   global packages (`brew`, system pip, base conda, `/Applications`). Use the
   repo-local env `$LAB/.conda/bin/python` and `./vmctl`.
5. **No personal data, credentials, real accounts or real HWIDs in the guest.**
   No shared folders, no USB passthrough, no clipboard sharing, NAT-only network.
   The harness enforces these settings on every work clone; do not re-enable them.
6. **Disk discipline:** host free space was ~52 GiB at setup. There must be at
   most two clones (`HWID Lab Base`, `HWID Lab Work`) at any time. Never create
   UTM snapshots or extra VMs. Run `./vmctl prune --keep 20 --yes` regularly, and
   `./vmctl doctor` / `./vmctl disk` before/after large work. Keep large build
   outputs inside the guest or delete them; do not commit them to git.
7. **Never `git push --force` or rewrite history** of `main`. Do not commit
   `runs/`, `.conda/`, or binaries. `gh` may not be authenticated; if a push is
   needed and auth is missing, stop and report it instead of trying to log in.

If a command seems to require breaking a rule, stop and report exactly what
you wanted to do and why.

## 3. Environment

- Repo: `~/dev/hwid-lab` (git, branch `main`; private GitHub `tiagoc211/hwid-lab`).
- Python env: `$LAB/.conda` (Python 3.12, editable install of `hwid_lab`, deps
  `click`, `pyyaml`, `rich`, `pytest`). Run tools as `./vmctl <cmd>` or
  `$LAB/.conda/bin/python -m pytest`. Delete `.conda/` to remove all Python
  tooling; nothing is installed globally.
- Host tooling assumed: macOS 26.4 on Apple M5 (16 GiB), UTM 5.0.9 at
  `/Applications/UTM.app/Contents/MacOS/utmctl`.
- Config: `config/lab.yaml` (VM names, timeouts, guest dir, work profile).

### VM roles

| Role | UTM name | Notes |
|---|---|---|
| source (read-only) | `EyeLine Windows 11 QA` | user's existing VM; never touched by `vmctl` |
| base (golden) | `HWID Lab Base` | pristine clone of source, normally stopped |
| work (disposable) | `HWID Lab Work` | rebuilt from base by `vmctl reset` |

Guest (work): Windows 11 Home ARM64, build 26300.x, 4 vCPU, 6 GiB RAM, 32 GB
disk (~33 GB free), PowerShell 5.1, QEMU Guest Agent. **No VS/WDK/compiler is
installed yet**; `C:\ProgramData\hwidlab\` is the staging directory used by
`vmctl`. No SSH/WinRM is needed: `utmctl exec` runs commands **as
`nt authority\system`** through the QEMU guest agent.

## 4. `vmctl` reference

Run from `$LAB`; `./vmctl --help` / `./vmctl <cmd> --help` for details.

| Command | What it does |
|---|---|
| `./vmctl doctor` | host/utmctl/VM/disk/run-log checks |
| `./vmctl status [--vm work\|base\|source]` | role, status, IPs, bundle size |
| `./vmctl disk` | host free space + bundle/run sizes |
| `./vmctl logs [--last N]` | recent runs (one line each) |
| `./vmctl prune [--keep N] [--max-age-days D] [--yes]` | delete old `runs/` dirs |
| `./vmctl clone-base [--force] [--stop-source-briefly]` | (re)create base from source |
| `./vmctl reset [--keep-secure-boot] [--no-test-signing] [--no-start] [--timeout S]` | **main loop:** delete work, fresh clone of base, patch, boot, wait agent, enable testsigning + reboot + verify |
| `./vmctl start\|stop --vm work\|base [--kill\|--request]` | start/stop a lab VM (only work/base) |
| `./vmctl exec [--vm work] [--timeout S] [--label L] -- <cmd> [args...]` | run command in guest as SYSTEM; stdout/stderr pass through; exits with guest exit code (124 on timeout) |
| `./vmctl run-ps [--vm work] [--timeout S] [--label L] <local.ps1> [-- extra args]` | ensure `C:\ProgramData\hwidlab`, push script, run via `powershell.exe -NoProfile -ExecutionPolicy Bypass -File` |
| `./vmctl push <local> <guest_path>` / `./vmctl pull <guest_path> <local>` | file transfer (parent dirs created on push) |
| `./vmctl health [--out file.json]` | push+run `lab/Health.ps1`; prints JSON, writes `runs/<run>/health.json` and `runs/last-health.json` |

Every exec / run-ps / push / pull / reset creates `runs/<UTCstamp>-<label>/`
with `meta.json`, `stdout.txt`, `stderr.txt` (reset: `meta.json` with all steps).
`vmctl exec` timeouts kill the whole `utmctl` process group; a hung guest cannot
hang the loop — recover with `./vmctl reset`.

### Work profiles (Secure Boot / test signing)

UTM's QEMU backend has **no separate Secure Boot setting**: it boots its
`edk2-aarch64-secure-code.fd` firmware whenever `QEMU.TPMDevice` is true, and
Secure Boot is enforced only when keys are enrolled. UTM also caches VM configs
in memory, so editing `TPMDevice` on disk is unreliable while UTM runs.

- **Default (driver) profile — `vmctl reset`:** the clone keeps its vTPM and
  secure firmware, but `Data/efi_vars.fd` is overwritten with UTM's keyless
  `edk2-arm-vars.fd` template. Firmware starts in **UEFI Setup Mode**:
  `Confirm-SecureBootUEFI` → `False`, the vTPM is still attached, and
  `bcdedit /set testsigning on` succeeds. `reset` sets it, reboots, and verifies
  `testsigning Yes`; the watermark "Test Mode" may appear on the desktop.
- **Secure Boot profile — `vmctl reset --keep-secure-boot`:** keeps the base
  variable store (Microsoft keys enrolled) → `Confirm-SecureBootUEFI` → `True`,
  test signing is skipped/blocked. Use only when a test explicitly concerns
  Secure Boot.
- `vmctl reset` takes ~2.5 min (clone ~20 s, boot+agent ~15–40 s, testsigning
  reboot ~40–60 s). `--keep-secure-boot` takes ~1 min. Timings vary.

## 5. Standard experiment loop

```sh
cd ~/dev/hwid-lab
./vmctl reset                                   # fresh work VM, test signing on
./vmctl health --out runs/baseline-health.json  # guest health JSON
./vmctl exec -- cmd.exe /c ver                  # capture "before" evidence
#  write experiment scripts under experiments/ (gitignored is NOT set for it;
#  commit useful ones under lab/ or experiments/), then:
./vmctl run-ps experiments/my-test.ps1
#  ... further exec / push / pull ...
./vmctl exec -- powershell.exe -NoProfile -Command "..."   # capture "after"
./vmctl logs --last 10
./vmctl reset                                   # roll back everything (or prune then reset)
```

Rules for experiments:
- One hypothesis per test; capture **before and after** values via `vmctl exec`
  and note the `runs/<...>` directory in the test matrix.
- If the guest BSODs, hangs, or `vmctl exec` returns 124 / "guest agent not
  ready": note the failing run directory, then `./vmctl reset` (it force-kills
  and deletes the work VM). Never try to repair the work VM by hand.
- Crash dumps: `vmctl pull 'C:\Windows\Minidump\<file>.dmp' runs/<...>/` before
  resetting if a BSOD is being investigated (dump collection is already enabled
  on the base; `dumpMode: 3` in health).
- Long-running or risky commands: pass `--timeout` and run them so a guest hang
  cannot stall the loop. `shutdown`/reboot commands may return nonzero — that
  is expected; detect readiness with `./vmctl start --vm work` (waits for agent).

## 6. Evidence and test tracking

- `lab/TestMatrix.csv` is the tracking sheet (16 cases `LAB-00..LAB-15`).
  Keep the header exactly. Fill `Result` with `Pass`, `Partial`, `Fail`,
  `Blocked` or `Not run`, plus `Run UTC`, target label, OS build/revision,
  architecture, firmware/devices, security state, tool build, actual result and
  evidence path (`runs/<...>/`). Use `Partial` when something only works on
  virtual QEMU hardware and cannot be concluded for real hardware.
- Docs: `docs/roadmap.md` (phases, architecture constraints, what a VM can and
  cannot validate) and `docs/test-plan.md` (concrete procedures for each case).
- Never claim "works on real hardware" or "undetected" from VM results. State
  the environment limits explicitly.

## 7. Current state (2026-12-24)

- `vmctl` implemented in `src/hwid_lab/` with 17 unit tests (`pytest` passes).
- Base cloned from source (source briefly stopped/restarted, verified running).
- `vmctl reset` verified end-to-end on Windows 11 ARM64 build 26300:
  agent ready, `bcdedit /set testsigning on` verified after reboot,
  `SecureBoot=False` in default profile, `SecureBoot=True` with
  `--keep-secure-boot`.
- `vmctl health` verified; JSON reports build/rev, Secure Boot, VBS status,
  dump mode, disks/adapters/memoryDevice counts; TPM WMI probe reports
  `unknown`/`TpmWmiException` in this VM (record it, do not treat as fatal).
- `push`/`pull` verified; parent dirs auto-created.
- Not yet done: guest compiler/WDK/VS toolchain, first ARM64 driver load test,
  any identifier-modifying code, x64 target. Next phases are in
  `docs/roadmap.md`.
- GitHub remote `origin` → `https://github.com/tiagoc211/hwid-lab` (private),
  initial commit pushed to `main`; `gh` is authenticated on this Mac.

## 8. Gotchas

- `utmctl clone`/`delete` refuse a running VM; only `clone-base
  --stop-source-briefly` may stop the source (and always restarts it in
  `finally`). `vmctl reset` requires the base to be stopped.
- Do not edit `config.plist` of running/cloned VMs expecting UTM to notice
  (in-memory cache); the keyless `efi_vars.fd` swap is used precisely because
  QEMU reads it directly. UTM may recreate `efi_vars.fd` on next boot if the
  file is missing — the harness always overwrites it with content instead.
- `utmctl exec` needs one `--cmd` before all guest argv; `vmctl exec -- ...`
  handles this. Batch files need `cmd.exe /c ...`; PowerShell scripts with
  `$`/quotes are safer via `vmctl run-ps` or a pushed `.ps1` than inline.
- Guest agent output is UTF-8-decoded with replacement; Windows commands often
  emit CRLF and may use the OEM code page (not UTF-8) for non-ASCII output.
- `vmctl exec` exit code is the guest process exit code; `utmctl` errors (e.g.
  agent unreachable) usually come back as exit 1 with the message on stderr.
- Base bundle `du` shows ~26 GiB and work another ~26 GiB, but APFS CoW means
  real host free space barely moves until the clone writes. Watch `df` via
  `vmctl disk`, not `du`.
