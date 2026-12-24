# phase2-realhw.ps1 - Phase 2 user-mode layer harness for the real x64 Windows laptop.
#
# Runs elevated (T3 Code started as administrator). Every invocation creates a
# run directory under C:\hwid-lab\runs\realhw\<stamp>-<label>\ holding a plain
# text transcript, HwidCtl stdout/stderr files, baseline JSON captures and a
# final step-result.json. Real identifiers stay local under runs\ (gitignored)
# unless deliberately uploaded to the Mac for diffing.
#
# Steps:
#   preflight   - OS/firmware/BitLocker/TPM/VBS/testsigning snapshot -> preflight.json
#   baseline    - capture-baseline.ps1 -> baseline-<label>.json
#   apply       - hwidctl.exe apply --seed SEED [--skip-arp | --skip-registry --skip-volume]
#                 optional: -CaptureAfter (baseline-applied.json), -ThenReboot
#   status      - hwidctl.exe status --json -> status-<label>.json
#   restore     - hwidctl.exe restore
#   conflict    - hwidctl.exe apply while journaled; expects exit code 3
#   failinject  - apply with HWIDCTL_FAIL_AFTER=N; expects exit 1 + rollback complete
#   arp-auto    - ARP-only apply -> capture -> sleep -AutoRestoreSeconds -> restore ->
#                 capture -> gateway ping. Internet/T3 are expected to drop while the
#                 gateway ARP entry is spoofed, so run this detached and poll the
#                 transcript; restore always runs even if a step fails.
#
# Exit code: 0 when the step met its expectation, 2 otherwise.
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [ValidateSet('preflight', 'baseline', 'apply', 'status', 'restore', 'conflict', 'failinject', 'arp-auto')]
    [string]$Step,
    [string]$Label = '',
    [string]$Seed = '',
    [ValidateSet('all', 'no-arp', 'arp-only')]
    [string]$Layers = 'all',
    [int]$FailAfter = 4,
    [int]$AutoRestoreSeconds = 20,
    [int]$RebootDelaySeconds = 10,
    [switch]$CaptureAfter,
    [switch]$ThenReboot,
    [string]$Exe = 'C:\ProgramData\hwidlab\hwidctl.exe',
    [string]$CaptureScript = 'C:\hwid-lab\lab\capture-baseline.ps1',
    [string]$RunsRoot = 'C:\hwid-lab\runs\realhw'
)

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
if (-not $Label) { $Label = $Step }
$stamp = [DateTime]::UtcNow.ToString('yyyyMMddTHHmmssZ')
$safeLabel = $Label -replace '[^A-Za-z0-9_.-]', '_'
$runDir = Join-Path $RunsRoot ("{0}-{1}" -f $stamp, $safeLabel)
New-Item -ItemType Directory -Force -Path $runDir | Out-Null
$logPath = Join-Path $runDir 'transcript.log'

function Log([string]$line) {
    $ts = [DateTime]::UtcNow.ToString('HH:mm:ss')
    $msg = "[{0}] {1}" -f $ts, $line
    # Write straight to the console host (stdout), never the PowerShell success
    # stream: callers capture function return values (paths, result hashtables)
    # and pipeline output from Log would corrupt them.
    [Console]::Out.WriteLine($msg)
    Add-Content -Path $logPath -Value $msg -Encoding UTF8
}

function Write-JsonFile([string]$path, $object) {
    $json = $object | ConvertTo-Json -Depth 8
    [IO.File]::WriteAllText($path, $json + "`n", (New-Object System.Text.UTF8Encoding($false)))
}

function Capture-Baseline([string]$name) {
    $path = Join-Path $runDir ("baseline-{0}.json" -f $name)
    Log ("capture baseline '{0}' -> {1}" -f $name, $path)
    $lines = & $CaptureScript
    $json = ($lines | Out-String).Trim()
    if (-not $json.StartsWith('{')) {
        throw ("capture-baseline[{0}] did not return JSON: {1}" -f $name, $json.Substring(0, [Math]::Min(200, $json.Length)))
    }
    $null = $json | ConvertFrom-Json
    [IO.File]::WriteAllText($path, $json + "`n", (New-Object System.Text.UTF8Encoding($false)))
    Log ("capture saved: {0} bytes={1}" -f $path, $json.Length)
    return $path
}

function Invoke-HwidCtl([string]$name, [string[]]$hwArgs, [hashtable]$envVars = @{}) {
    $outPath = Join-Path $runDir ("{0}.out.txt" -f $name)
    $errPath = Join-Path $runDir ("{0}.err.txt" -f $name)
    $saved = @{}
    foreach ($k in $envVars.Keys) {
        $saved[$k] = [Environment]::GetEnvironmentVariable($k, 'Process')
        [Environment]::SetEnvironmentVariable($k, $envVars[$k], 'Process')
    }
    try {
        $p = Start-Process -FilePath $Exe -ArgumentList $hwArgs -PassThru -Wait -WindowStyle Hidden `
            -RedirectStandardOutput $outPath -RedirectStandardError $errPath
        $code = $p.ExitCode
    } finally {
        foreach ($k in $envVars.Keys) { [Environment]::SetEnvironmentVariable($k, $saved[$k], 'Process') }
    }
    $outText = ''
    $errText = ''
    if (Test-Path $outPath) { $outText = ([Text.Encoding]::UTF8.GetString([IO.File]::ReadAllBytes($outPath))).Trim() }
    if (Test-Path $errPath) { $errText = ([Text.Encoding]::UTF8.GetString([IO.File]::ReadAllBytes($errPath))).Trim() }
    Log ("{0}: rc={1}" -f $name, $code)
    foreach ($line in ($outText -split "`r?`n")) { if ($line) { Log ("  out: " + $line) } }
    foreach ($line in ($errText -split "`r?`n")) { if ($line) { Log ("  err: " + $line) } }
    return @{ exitCode = $code; out = $outText; err = $errText }
}

function Get-LayerArgs([string]$layers) {
    if ($layers -eq 'no-arp') { return @('--skip-arp') }
    if ($layers -eq 'arp-only') { return @('--skip-registry', '--skip-volume') }
    return @()
}

function Finish([bool]$ok, [hashtable]$extra = @{}) {
    $result = [ordered]@{
        step       = $Step
        label      = $Label
        seed       = $Seed
        layers     = $Layers
        ok         = $ok
        runDir     = $runDir
        finishedUtc = [DateTime]::UtcNow.ToString('o')
    }
    foreach ($k in $extra.Keys) { $result[$k] = $extra[$k] }
    Write-JsonFile (Join-Path $runDir 'step-result.json') $result
    Log ("STEP RESULT: ok={0} runDir={1}" -f $ok, $runDir)
    if ($ok) { exit 0 } else { exit 2 }
}

try {
    Log ("step={0} label={1} user={2}\{3} runDir={4}" -f $Step, $Label, $env:USERDOMAIN, $env:USERNAME, $runDir)

    if ($Step -eq 'preflight') {
        $isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
            [Security.Principal.WindowsBuiltInRole]::Administrator)
        $os = Get-CimInstance Win32_OperatingSystem
        $sb = $null; $sbErr = $null
        try { $sb = Confirm-SecureBootUEFI } catch { $sbErr = $_.Exception.Message }
        $bl = $null; $blErr = $null
        try {
            $v = Get-BitLockerVolume -MountPoint 'C:'
            $bl = [ordered]@{
                volumeStatus       = [string]$v.VolumeStatus
                protectionStatus   = [string]$v.ProtectionStatus
                encryptionMethod   = [string]$v.EncryptionMethod
                lockStatus         = [string]$v.LockStatus
                encryptionPercentage = $v.EncryptionPercentage
                keyProtectorTypes  = @($v.KeyProtector | ForEach-Object { [string]$_.KeyProtectorType })
            }
        } catch { $blErr = $_.Exception.Message }
        $tpm = $null; $tpmErr = $null
        try {
            $t = Get-Tpm
            $tpm = [ordered]@{ present = $t.TpmPresent; ready = $t.TpmReady; enabled = $t.TpmEnabled; activated = $t.TpmActivated }
        } catch { $tpmErr = $_.Exception.Message }
        $dg = $null
        try {
            $d = Get-CimInstance -Namespace 'root\Microsoft\Windows\DeviceGuard' -ClassName Win32_DeviceGuard -ErrorAction Stop
            $dg = [ordered]@{
                vbsStatus          = $d.VirtualizationBasedSecurityStatus
                servicesConfigured = @($d.SecurityServicesConfigured)
                servicesRunning    = @($d.SecurityServicesRunning)
            }
        } catch {}
        $bcdText = (& bcdedit.exe /enum '{current}' 2>&1 | Out-String)
        $testsigning = ($bcdText -match '(?im)^testsigning\s+Yes\s*$')
        $hv = (Get-CimInstance Win32_ComputerSystem).HypervisorPresent
        $ver = $null
        if (Test-Path $Exe) { $ver = ((& $Exe version 2>&1 | Out-String).Trim()) }
        $info = [ordered]@{
            utc              = [DateTime]::UtcNow.ToString('o')
            computer         = $env:COMPUTERNAME
            user             = "$env:USERDOMAIN\$env:USERNAME"
            isAdmin          = $isAdmin
            os               = [ordered]@{ caption = $os.Caption; version = $os.Version; build = $os.BuildNumber; arch = $os.OSArchitecture; lastBootUtc = $os.LastBootUpTime.ToUniversalTime().ToString('o') }
            secureBoot       = $sb
            secureBootError  = $sbErr
            bitlockerC       = $bl
            bitlockerError   = $blErr
            tpm              = $tpm
            tpmError         = $tpmErr
            deviceGuard      = $dg
            hypervisorPresent = $hv
            testsigning      = $testsigning
            bcd              = (($bcdText -replace "`r", '') -split "`n")
            exe              = $Exe
            exeExists        = (Test-Path $Exe)
            hwidctlVersion   = $ver
            diskFreeGB       = [math]::Round((Get-PSDrive C).Free / 1GB, 2)
        }
        Write-JsonFile (Join-Path $runDir 'preflight.json') $info
        Log ($info | ConvertTo-Json -Depth 6)
        if (-not $isAdmin) { Finish $false @{ error = 'not elevated' } }
        Finish $true
    }

    if ($Step -eq 'baseline') {
        $p = Capture-Baseline $Label
        Finish $true @{ baseline = [IO.Path]::GetFileName($p) }
    }

    if ($Step -eq 'apply') {
        $hwArgs = @('apply', '--seed', $Seed)
        $hwArgs += Get-LayerArgs $Layers
        $r = Invoke-HwidCtl 'apply' $hwArgs
        if ($CaptureAfter) { $null = Capture-Baseline 'applied' }
        if ($ThenReboot) {
            Log ("scheduling reboot in {0}s" -f $RebootDelaySeconds)
            $null = & shutdown.exe /r /t $RebootDelaySeconds /f /c "hwid-lab Phase 2 apply step"
            Log ("shutdown.exe rc={0}" -f $LASTEXITCODE)
        }
        Finish ($r.exitCode -eq 0) @{ exitCode = $r.exitCode; rebootScheduled = [bool]$ThenReboot }
    }

    if ($Step -eq 'status') {
        $r = Invoke-HwidCtl ('status-' + $safeLabel) @('status', '--json')
        if ($r.out.StartsWith('{')) {
            [IO.File]::WriteAllText((Join-Path $runDir ("status-{0}.json" -f $safeLabel)), $r.out + "`n", (New-Object System.Text.UTF8Encoding($false)))
        }
        Finish ($r.exitCode -eq 0) @{ exitCode = $r.exitCode }
    }

    if ($Step -eq 'restore') {
        $r = Invoke-HwidCtl 'restore' @('restore')
        Finish ($r.exitCode -eq 0) @{ exitCode = $r.exitCode }
    }

    if ($Step -eq 'conflict') {
        $r = Invoke-HwidCtl 'apply-conflict' @('apply', '--seed', 'should-conflict')
        $ok = ($r.exitCode -eq 3) -and (($r.out + $r.err) -match 'journal already exists')
        Finish $ok @{ exitCode = $r.exitCode; expected = 3 }
    }

    if ($Step -eq 'failinject') {
        $r = Invoke-HwidCtl 'apply-failinject' @('apply', '--seed', $Seed) @{ HWIDCTL_FAIL_AFTER = [string]$FailAfter }
        $ok = ($r.exitCode -eq 1) -and (($r.out + $r.err) -match 'rollback complete')
        if ($CaptureAfter) { $null = Capture-Baseline 'after-rollback' }
        Finish $ok @{ exitCode = $r.exitCode; expected = 1; failAfter = $FailAfter }
    }

    if ($Step -eq 'arp-auto') {
        try {
            $null = Capture-Baseline 'arp-before'
            $r1 = Invoke-HwidCtl 'apply-arp' @('apply', '--seed', $Seed, '--skip-registry', '--skip-volume')
            if ($r1.exitCode -ne 0) { throw ("ARP apply failed rc={0}" -f $r1.exitCode) }
            $null = Capture-Baseline 'arp-applied'
            Log ("sleeping {0}s with spoofed gateway ARP (internet/T3 expected down) ..." -f $AutoRestoreSeconds)
            Start-Sleep -Seconds $AutoRestoreSeconds
            $r2 = Invoke-HwidCtl 'restore-arp' @('restore')
            if ($r2.exitCode -ne 0) { throw ("restore failed rc={0}" -f $r2.exitCode) }
            $null = Capture-Baseline 'arp-restored'
            $gw = ''
            try {
                $route = Get-NetRoute -DestinationPrefix '0.0.0.0/0' -ErrorAction Stop |
                    Where-Object { $_.NextHop -and $_.NextHop -ne '0.0.0.0' } |
                    Sort-Object RouteMetric, InterfaceMetric | Select-Object -First 1
                if ($route) { $gw = $route.NextHop }
            } catch {}
            $ping = $null
            if ($gw) { $ping = Test-Connection -ComputerName $gw -Count 1 -Quiet -ErrorAction SilentlyContinue }
            Log ("after restore: gateway={0} ping={1}" -f $gw, $ping)
            Finish ($ping -eq $true) @{ gateway = $gw; ping = $ping }
        } catch {
            Log ("arp-auto error: " + $_.Exception.Message)
            try { $null = Invoke-HwidCtl 'restore-arp-finally' @('restore') } catch { Log ("finally restore error: " + $_.Exception.Message) }
            Finish $false @{ error = $_.Exception.Message }
        }
    }
} catch {
    Log ("ERROR: " + $_.Exception.Message)
    try { Write-JsonFile (Join-Path $runDir 'step-error.json') @{ step = $Step; error = $_.Exception.Message; utc = [DateTime]::UtcNow.ToString('o') } } catch {}
    exit 2
}
