# phase3-realhw.ps1 - Phase 3 UEFI SMBIOS harness for the dedicated x64 laptop.
#
# Runs locally on the laptop (elevated). Prints only derived booleans / sizes /
# short status tokens; raw artifacts stay in C:\hwid-lab\runs\realhw\p3\<stamp>-<label>\
# and are uploaded to the Mac relay (POST <Relay>/upload/<name>, header
# X-Hwid-Token) for local diffing. Raw identifiers are never printed.
#
# Steps:
#   status    read-only: Secure Boot, testsigning, BitLocker, firmware entry count, bootsequence
#   baseline  capture lab\capture-baseline.ps1 -> baseline.json (+ upload)
#   stage     copy smbios-x64.efi -> smbios.efi, run lab\uefi\stage-smbios.ps1, verify
#             one-shot bootsequence; with -ThenReboot schedules a reboot only if staging verified
#   bootorder -Move first|ours-then-bootmgr|after-bootmgr : reorder the firmware
#             displayorder so our HWID Lab UEFI SMBIOS entry runs before Windows
#             Boot Manager (auto-every-boot), optionally {bootmgr} right after ours,
#             or restore our entry to just after {bootmgr}
#   collect   after Windows boots: collect report/raw tables from ESP, dump Windows
#             raw SMBIOS, capture baseline, compare payloads byte-for-byte, upload all
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [ValidateSet('status', 'baseline', 'stage', 'collect', 'bootorder')]
    [string]$Step,
    [ValidateSet('first', 'ours-then-bootmgr', 'after-bootmgr')]
    [string]$Move = 'first',
    [string]$Mode = 'probe',
    [string]$Seed = 'phase3-laptop',
    [string]$Chain = '',
    [string]$Label = 'run',
    [switch]$ThenReboot,
    [int]$RebootDelaySeconds = 25,
    [string]$Repo = 'C:\hwid-lab',
    [string]$UefiDir = 'C:\ProgramData\hwidlab\uefi',
    [string]$Relay = 'http://192.168.1.71:8765',
    [string]$Token = '081ff81925a8adf4ee62a111'
)
$ErrorActionPreference = 'Continue'
$ProgressPreference = 'SilentlyContinue'
[Console]::OutputEncoding = [Text.UTF8Encoding]::new($false)

$stamp = (Get-Date).ToUniversalTime().ToString('yyyyMMddTHHmmssZ')
$runDir = Join-Path $Repo ("runs\realhw\p3\{0}-{1}" -f $stamp, $Label)
New-Item -ItemType Directory -Force -Path $runDir | Out-Null
$logPath = Join-Path $runDir 'transcript.log'
function Log([string]$m) {
    [Console]::Out.WriteLine($m)
    Add-Content -Path $logPath -Value $m -Encoding UTF8
}
function Utf8NoBom([string]$s) { New-Object System.Text.UTF8Encoding($false) }
function IsEmpty($v) { ($null -eq $v) -or ([string]$v).Trim() -eq '' }
function Upload([string]$local, [string]$name) {
    if (-not (Test-Path -LiteralPath $local)) { Log ("UPLOAD {0} MISSING" -f $name); return $false }
    $resp = & curl.exe -fsS --max-time 30 -X POST -H "X-Hwid-Token: $Token" --data-binary "@$local" "$Relay/upload/$name" 2>&1
    $ok = ($LASTEXITCODE -eq 0)
    Log ("UPLOAD {0} ok={1} {2}" -f $name, $ok, (($resp -join ' ').Trim()))
    return $ok
}
function Sha256File([string]$path) { (Get-FileHash -Algorithm SHA256 -LiteralPath $path).Hash.ToLower() }
function Sha256Bytes([byte[]]$bytes) {
    $sha = [Security.Cryptography.SHA256]::Create()
    try { return ([BitConverter]::ToString($sha.ComputeHash($bytes)) -replace '-', '').ToLower() } finally { $sha.Dispose() }
}
function Capture-Baseline([string]$name) {
    $lines = & (Join-Path $Repo 'lab\capture-baseline.ps1')
    $json = ($lines | Out-String).Trim()
    if (-not $json.StartsWith('{')) { Log ("baseline_json=False name={0}" -f $name); return $null }
    $path = Join-Path $runDir ("baseline-{0}.json" -f $name)
    [IO.File]::WriteAllText($path, $json + "`n", (Utf8NoBom $json))
    $b = $json | ConvertFrom-Json
    Log ("baseline[{0}] bytes={1} upload={2}" -f $name, $json.Length, (Upload $path ("p3-{0}-baseline-{1}.json" -f $Label, $name)))
    Log ("  systemUuid_nonempty={0} identifyingNumber_empty={1} biosSerial_empty={2}" -f (-not (IsEmpty $b.computer.value.systemUuid)), (IsEmpty $b.computer.value.identifyingNumber), (IsEmpty $b.computer.value.biosSerial))
    Log ("  systemFamily_empty={0} systemSkuNumber_empty={1} csp_sku_empty={2}" -f (IsEmpty $b.computer.value.systemFamily), (IsEmpty $b.computer.value.systemSkuNumber), (IsEmpty $b.computer.value.skuNumber))
    Log ("  baseboard_serial_empty={0} baseboard_product_empty={1}" -f (IsEmpty $b.baseboard.value.serialNumber), (IsEmpty $b.baseboard.value.product))
    Log ("  chassis_status_observed={0} chassisSerial_empty={1} chassisAsset_empty={2}" -f (@($b.chassis.status) -contains 'observed'), (IsEmpty $b.chassis.value.serialNumber), (IsEmpty $b.chassis.value.smbiosAssetTag))
    $dimms = @($b.memoryModules.value)
    Log ("  dimm_count={0} dimm_serial_empty={1} dimm_part_empty={2}" -f $dimms.Count, @($dimms | Where-Object { IsEmpty $_.serialNumber }).Count, @($dimms | Where-Object { IsEmpty $_.partNumber }).Count)
    return $path
}

Log ("step={0} label={1} run={2}" -f $Step, $Label, $runDir)

if ($Step -eq 'status') {
    $isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
    Log ("now={0} isAdmin={1}" -f (Get-Date).ToString('o'), $isAdmin)
    try { Log ("secureBoot=" + (Confirm-SecureBootUEFI)) } catch { Log ("secureBoot=ERROR:" + $_.Exception.Message) }
    $cur = (& bcdedit.exe /enum '{current}') -join "`n"
    Log ("testsigning=" + $(if ($cur -match '(?im)^\s*testsigning\s+(\S+)') { $Matches[1] } else { 'absent' }))
    try { Log ("bitlocker=" + (Get-BitLockerVolume -MountPoint 'C:').VolumeStatus) } catch { Log ("bitlocker=ERROR:" + $_.Exception.Message) }
    $fwAll = (& bcdedit.exe /enum firmware) -join "`n"
    $fwMgr = (& bcdedit.exe /enum '{fwbootmgr}') -join "`n"
    Log ("fw_hwid_entries=" + ([regex]::Matches($fwAll, '(?im)^\s*description\s+.*HWID Lab.*$')).Count)
    Log ("bootsequence_present=" + [bool]($fwMgr -match '(?im)^\s*bootsequence\s+\{'))
    Log ("hwid_uefi_staged=" + (Test-Path (Join-Path $UefiDir 'smbios.efi')))
}

if ($Step -eq 'baseline') {
    $null = Capture-Baseline 'before'
}

if ($Step -eq 'stage') {
    $exe = Join-Path $UefiDir 'smbios-x64.efi'
    if (-not (Test-Path -LiteralPath $exe)) { Log ("stage_exe_missing=True path=" + $exe); exit 1 }
    Copy-Item -LiteralPath $exe -Destination (Join-Path $UefiDir 'smbios.efi') -Force
    Log ("staged_exe_bytes=" + (Get-Item (Join-Path $UefiDir 'smbios.efi')).Length)
    $a = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', (Join-Path $Repo 'lab\uefi\stage-smbios.ps1'), '-Mode', $Mode, '-Seed', $Seed)
    if ($Chain -ne '') { $a += @('-Chain', $Chain) }
    $out = & powershell.exe @a 2>&1
    $rc = $LASTEXITCODE
    $src = ($out | Out-String)
    [IO.File]::WriteAllText((Join-Path $runDir 'stage-output.txt'), $src, (Utf8NoBom $src))
    $lines = $src -split "`r?`n"
    $cfgLine = ($lines | Where-Object { $_ -like 'config:*' } | Select-Object -First 1)
    $entryLine = ($lines | Where-Object { $_ -like 'entry:*' } | Select-Object -First 1)
    $fwMgr = (& bcdedit.exe /enum '{fwbootmgr}') -join "`n"
    $fwAll = (& bcdedit.exe /enum firmware) -join "`n"
    $bm = (& bcdedit.exe /enum '{bootmgr}') -join "`n"
    $bsSet = [bool]($fwMgr -match '(?im)^\s*bootsequence\s+\{')
    $hwidN = ([regex]::Matches($fwAll, '(?im)^\s*description\s+.*HWID Lab.*$')).Count
    $bmOk = [bool]($bm -match '(?im)^\s*path\s+\\EFI\\Microsoft\\Boot\\bootmgfw\.efi\s*$')
    Log ("stage_rc=" + $rc)
    Log ("stage_config=" + $(if ($cfgLine) { ($cfgLine -replace "`r", '') } else { 'MISSING' }))
    Log ("stage_entry=" + $(if ($entryLine) { ($entryLine -replace "`r", '') } else { 'MISSING' }))
    Log ("bootsequence_set=" + $bsSet)
    Log ("hwid_entries=" + $hwidN)
    Log ("bootmgr_untouched=" + $bmOk)
    $null = Upload (Join-Path $runDir 'stage-output.txt') ("p3-{0}-stage-output.txt" -f $Label)
    $ok = ($rc -eq 0) -and $bsSet -and ($hwidN -ge 1) -and $bmOk
    if ($ThenReboot -and $ok) {
        Log ("reboot_at=" + (Get-Date).ToUniversalTime().AddSeconds($RebootDelaySeconds).ToString('o'))
        & shutdown.exe /r /t $RebootDelaySeconds /f
        Log "reboot_scheduled=True"
    } else {
        Log "reboot_scheduled=False"
        if ($ThenReboot -and -not $ok) { Log "stage_verify_failed=True" }
    }
}

if ($Step -eq 'bootorder') {
    function Get-OurEntryId {
        $fwLines = @(& bcdedit.exe /enum firmware)
        $cur = $null
        foreach ($ln in $fwLines) {
            if ($ln -match '^\s*identifier\s+(\{[0-9a-fA-F\-]+\})') { $cur = $Matches[1] }
            elseif ($ln -match '^\s*description\s+HWID Lab UEFI SMBIOS\s*$') { return $cur }
        }
        return $null
    }
    function Get-FwOrder {
        $ids = @(); $inOrder = $false
        foreach ($ln in @(& bcdedit.exe /enum '{fwbootmgr}')) {
            if ($ln -match '^\s*displayorder\s+(.*)$') {
                $inOrder = $true
                foreach ($m in [regex]::Matches($Matches[1], '\{[^}]+\}')) { $ids += $m.Value }
                continue
            }
            if ($inOrder) {
                if ($ln -match '^\s*(\{[^}]+\})\s*$') { $ids += $Matches[1]; continue }
                $inOrder = $false
            }
        }
        return ,$ids
    }
    $ourId = Get-OurEntryId
    Log ("our_entry_found=" + [bool]$ourId)
    if (-not $ourId) { Log "bootorder_aborted=True"; exit 1 }
    $ids = Get-FwOrder
    Log ("order_before_count=" + $ids.Count)
    Log ("order_before_first_is_ours=" + ($ids.Count -gt 0 -and $ids[0] -eq $ourId))
    Log ("order_before_bootmgr_index=" + [array]::IndexOf([string[]]$ids, '{bootmgr}'))
    $rest = @($ids | Where-Object { $_ -ne $ourId })
    if ($Move -eq 'first') {
        $new = @($ourId) + $rest
    } elseif ($Move -eq 'ours-then-bootmgr') {
        $rest2 = @($rest | Where-Object { $_ -ne '{bootmgr}' })
        $new = @($ourId, '{bootmgr}') + $rest2
    } else {
        $rest2 = @($rest | Where-Object { $_ -ne '{bootmgr}' })
        $new = @('{bootmgr}') + @($ourId) + $rest2
    }
    $setOut = & bcdedit.exe /set '{fwbootmgr}' displayorder @new 2>&1
    $setRc = $LASTEXITCODE
    Log ("bcdedit_rc=" + $setRc)
    $ids2 = Get-FwOrder
    Log ("order_after_count=" + $ids2.Count)
    Log ("order_after_first_is_ours=" + ($ids2.Count -gt 0 -and $ids2[0] -eq $ourId))
    Log ("order_after_bootmgr_index=" + [array]::IndexOf([string[]]$ids2, '{bootmgr}'))
    Log ("order_set_preserved=" + (((@($new | Sort-Object)) -join '|') -eq ((@($ids2 | Sort-Object)) -join '|')))
    $bmIdx = [array]::IndexOf([string[]]$ids2, '{bootmgr}')
    $okOrder = ($setRc -eq 0) -and ($ids2.Count -gt 0) -and (
        ($Move -eq 'first' -and $ids2[0] -eq $ourId) -or
        ($Move -eq 'ours-then-bootmgr' -and $ids2[0] -eq $ourId -and $bmIdx -eq 1) -or
        ($Move -eq 'after-bootmgr' -and $bmIdx -eq 0)
    )
    if ($ThenReboot -and $okOrder) {
        Log ("reboot_at=" + (Get-Date).ToUniversalTime().AddSeconds($RebootDelaySeconds).ToString('o'))
        & shutdown.exe /r /t $RebootDelaySeconds /f
        Log "reboot_scheduled=True"
    } else {
        Log "reboot_scheduled=False"
    }
}

if ($Step -eq 'collect') {
    $outDir = Join-Path $UefiDir 'out'
    New-Item -ItemType Directory -Force -Path $outDir | Out-Null
    $c = & powershell.exe -NoProfile -ExecutionPolicy Bypass -File (Join-Path $Repo 'lab\uefi\collect-smbios.ps1') 2>&1
    $csrc = ($c | Out-String)
    [IO.File]::WriteAllText((Join-Path $runDir 'collect-output.txt'), $csrc, (Utf8NoBom $csrc))
    $reportOnEsp = $csrc -match '--- smbios-report\.txt ---'
    $chainFailPresent = $csrc -match '(?m)^--- smbios-chainload-failed\.txt ---\s*$'
    Log ("collect_rc={0} report_on_esp={1} chainload_failed_marker={2}" -f $LASTEXITCODE, $reportOnEsp, $chainFailPresent)
    foreach ($f in 'smbios-report.txt', 'smbios-config.txt', 'smbios-raw-before.bin', 'smbios-raw-after.bin') {
        $p = Join-Path $outDir $f
        if (Test-Path -LiteralPath $p) { Copy-Item -LiteralPath $p -Destination (Join-Path $runDir $f) -Force }
    }
    if ($reportOnEsp) {
        $rep = Get-Content -Raw (Join-Path $runDir 'smbios-report.txt')
        $rep = ($rep -replace "`r", '')
        Log ("report_selected_source_smbios3=" + [bool]($rep -match '(?m)^selected_source=smbios3$'))
        Log ("report_selected_source_smbios2=" + [bool]($rep -match '(?m)^selected_source=smbios2$'))
        Log ("report_result_ok=" + [bool]($rep -match '(?m)^result=OK'))
        Log ("report_chain_windows=" + [bool]($rep -match '(?m)^chain=windows$'))
        Log ("report_chain_skip=" + [bool]($rep -match '(?m)^chain=skip$'))
        Log ("report_patch_summary=" + $(if ($rep -match '(?m)^patch_summary:.*$') { $Matches[0] } else { 'none' }))
        Log ("report_table_before=" + $(if ($rep -match '(?m)^table_before total=.*$') { ($Matches[0] -replace '^table_before ', '') } else { 'none' }))
        Log ("report_rebuilt=" + $(if ($rep -match '(?m)^rebuilt:.*$') { $Matches[0] } else { 'none' }))
        Log ("report_install_smbios3_rc0=" + [bool]($rep -match '(?m)^install SMBIOS3_TABLE_GUID rc=0x0+ eps='))
        Log ("report_install_smbios2_rc0=" + [bool]($rep -match '(?m)^install SMBIOS_TABLE_GUID rc=0x0+ eps='))
        Log ("report_sha256_selftest_ok=" + [bool]($rep -match '(?m)^sha256_selftest=ok$'))
        Log ("report_config_found=" + [bool]($rep -match '(?m)^config_file=found$'))
    }

    # Windows' raw view + baseline
    $d = & powershell.exe -NoProfile -ExecutionPolicy Bypass -File (Join-Path $Repo 'lab\uefi\dump-windows-smbios.ps1') 2>&1
    Log ("dump_rc={0} dump_out={1}" -f $LASTEXITCODE, (($d -join ' ').Trim()))
    $wpath = Join-Path $outDir 'windows-smbios-raw.bin'
    if (Test-Path -LiteralPath $wpath) { Copy-Item -LiteralPath $wpath -Destination (Join-Path $runDir 'windows-smbios-raw.bin') -Force }
    $mlen = -1
    $mp = Get-ItemProperty 'HKLM:\SYSTEM\CurrentControlSet\Services\mssmbios\Data' -ErrorAction SilentlyContinue
    if ($mp -and $null -ne $mp.SMBiosData) { $mlen = $mp.SMBiosData.Length }
    Log ("mssmbios_len=" + $mlen)

    $rbPath = Join-Path $runDir 'smbios-raw-before.bin'
    $raPath = Join-Path $runDir 'smbios-raw-after.bin'
    $wRawPath = Join-Path $runDir 'windows-smbios-raw.bin'
    $rbBytes = if (Test-Path -LiteralPath $rbPath) { [IO.File]::ReadAllBytes($rbPath) } else { $null }
    $raBytes = if (Test-Path -LiteralPath $raPath) { [IO.File]::ReadAllBytes($raPath) } else { $null }
    Log ("raw_before_bytes=" + $(if ($rbBytes) { $rbBytes.Length } else { -1 }))
    Log ("raw_after_bytes=" + $(if ($raBytes) { $raBytes.Length } else { -1 }))
    if (Test-Path -LiteralPath $wRawPath) {
        $wr = [IO.File]::ReadAllBytes($wRawPath)
        Log ("windows_raw_bytes=" + $wr.Length)
        if ($wr.Length -ge 8) {
            $payload = New-Object byte[] ($wr.Length - 8)
            [Array]::Copy($wr, 8, $payload, 0, $payload.Length)
            $hdrLen = [BitConverter]::ToUInt32($wr, 4)
            Log ("windows_raw_header=used20:{0};major:{1};minor:{2};dmirev:{3};len:{4};len_ok:{5}" -f $wr[0], $wr[1], $wr[2], $wr[3], $hdrLen, ($hdrLen -eq $payload.Length))
            $wHash = Sha256Bytes $payload
            $wMatchesRb = if ($rbBytes) { $wHash -eq (Sha256Bytes $rbBytes) } else { $false }
            $wMatchesRa = if ($raBytes) { $wHash -eq (Sha256Bytes $raBytes) } else { $false }
            Log ("windows_payload_matches_raw_before=" + $wMatchesRb)
            Log ("windows_payload_matches_raw_after=" + $wMatchesRa)
            Log ("mssmbios_equals_windows_raw=" + ($mlen -eq $wr.Length))
        }
    } else { Log "windows_raw_missing=True" }

    # baseline after boot
    $null = Capture-Baseline 'after'

    foreach ($f in 'smbios-report.txt', 'smbios-config.txt', 'smbios-raw-before.bin', 'smbios-raw-after.bin', 'windows-smbios-raw.bin', 'collect-output.txt') {
        $p = Join-Path $runDir $f
        if (Test-Path -LiteralPath $p) { $null = Upload $p ("p3-{0}-{1}" -f $Label, $f) }
    }
}

Log ("done step={0} run={1}" -f $Step, $runDir)
exit 0
