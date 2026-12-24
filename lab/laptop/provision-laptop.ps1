# provision-laptop.ps1 - provision the real x64 Windows test laptop (run elevated, PowerShell 5.1+).
#
# Installs from Microsoft only:
#   - Visual Studio 2022 Build Tools: Desktop development with C++ (x64 tools),
#     Windows 11 SDK 26100
#   - Windows 11 SDK 26100 (fallback if the VS component did not install it)
#   - Windows Driver Kit 10.0.26100 (skip with -SkipWdk; needed for Phase 4 drivers)
#   - Git for Windows + Python 3.12 via winget (best effort, skip with -SkipWingetPackages)
#
# Writes a JSON report to C:\ProgramData\hwidlab\laptop-provision.json and exits
# nonzero only when the core C++ toolchain (VS + MSVC x64 + Windows SDK) failed.
# Installers are cached in C:\ProgramData\hwidlab\setup. Idempotent-ish.
#
# Usage (elevated):
#   powershell -NoProfile -ExecutionPolicy Bypass -File C:\hwid-lab\lab\laptop\provision-laptop.ps1
#
# Run it detached and poll for the report, e.g.:
#   $log = 'C:\ProgramData\hwidlab\logs\provision.out.log'
#   New-Item -ItemType Directory -Force 'C:\ProgramData\hwidlab\logs' | Out-Null
#   Start-Process powershell.exe -ArgumentList '-NoProfile','-ExecutionPolicy','Bypass','-File','C:\hwid-lab\lab\laptop\provision-laptop.ps1' `
#       -RedirectStandardOutput $log -RedirectStandardError ($log + '.err') -WindowStyle Hidden
# The Windows PowerShell 5.1 file is saved as ASCII to avoid BOM/encoding problems.
[CmdletBinding()]
param(
    [switch]$SkipWdk,
    [switch]$SkipWingetPackages
)

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
$root = 'C:\ProgramData\hwidlab'
$setup = Join-Path $root 'setup'
New-Item -ItemType Directory -Force -Path $setup | Out-Null
$report = [ordered]@{ schema = 1; startedUtc = [DateTime]::UtcNow.ToString('o'); steps = @(); ok = $false }
$script:coreFailed = $false

function Say([string]$msg) {
    Write-Output ("[provision {0}] {1}" -f ([DateTime]::UtcNow.ToString('HH:mm:ss')), $msg)
}

function Record([string]$name, [hashtable]$data) {
    $entry = [ordered]@{ step = $name }
    foreach ($k in $data.Keys) { $entry[$k] = $data[$k] }
    $script:report.steps += $entry
}

function Download([string]$url, [string]$dest, [string]$label) {
    if ((Test-Path $dest) -and ((Get-Item $dest).Length -gt 500000)) {
        Say "$label already downloaded ($((Get-Item $dest).Length) bytes)"
        return
    }
    Say "downloading $label from $url"
    $sw = [Diagnostics.Stopwatch]::StartNew()
    Invoke-WebRequest -Uri $url -OutFile $dest -UseBasicParsing -TimeoutSec 900
    Say "$label downloaded: $((Get-Item $dest).Length) bytes in $([int]$sw.Elapsed.TotalSeconds)s"
}

function Invoke-Installer([string]$exe, [string]$argLine, [string]$label, [string]$logHint) {
    Say "running $label ..."
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $p = Start-Process -FilePath $exe -ArgumentList $argLine -PassThru -Wait -WindowStyle Hidden
    $code = $p.ExitCode
    Say "$label finished: exit=$code elapsed=$([int]$sw.Elapsed.TotalSeconds)s"
    Record $label @{ exe = $exe; args = $argLine; exitCode = $code; elapsedSeconds = [int]$sw.Elapsed.TotalSeconds; logHint = $logHint }
    # 0 = success, 3010/1641 = success but reboot required.
    if (@(0, 3010, 1641) -notcontains $code) { throw "$label failed with exit code $code (log: $logHint)" }
}

function Find-VsInstall {
    $vswhere = 'C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe'
    if (Test-Path $vswhere) {
        $found = & $vswhere -latest -products * -property installationPath 2>$null | Select-Object -First 1
        if ($found -and (Test-Path (Join-Path $found 'Common7\Tools\VsDevCmd.bat'))) { return $found }
    }
    return $null
}

function Invoke-WingetPackage([string]$id, [string]$label, [int]$timeoutSec) {
    $wingetCmd = Get-Command winget.exe -ErrorAction SilentlyContinue | Select-Object -First 1
    if (-not $wingetCmd) {
        Say "$label skipped: winget.exe not found"
        Record $label @{ id = $id; skipped = $true }
        return $false
    }
    $safe = $id -replace '[^A-Za-z0-9.-]', '_'
    $outLog = Join-Path $root ("winget-" + $safe + ".out.log")
    $errLog = Join-Path $root ("winget-" + $safe + ".err.log")
    Say "winget install $id (timeout ${timeoutSec}s) ..."
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $wargs = @('install', '-e', '--id', $id, '--source', 'winget', '--accept-package-agreements',
               '--accept-source-agreements', '--disable-interactivity', '--silent')
    $p = Start-Process -FilePath $wingetCmd.Source -ArgumentList $wargs -PassThru -WindowStyle Hidden `
        -RedirectStandardOutput $outLog -RedirectStandardError $errLog
    $exited = $p.WaitForExit($timeoutSec * 1000)
    if (-not $exited) {
        try { $p.Kill() } catch {}
        Say "$label winget timed out after ${timeoutSec}s and was stopped"
        Record $label @{ id = $id; timedOut = $true; elapsedSeconds = $timeoutSec; outLog = $outLog; errLog = $errLog }
        return $false
    }
    $code = $p.ExitCode
    Say "$label winget exit=$code elapsed=$([int]$sw.Elapsed.TotalSeconds)s"
    Record $label @{ id = $id; exitCode = $code; elapsedSeconds = [int]$sw.Elapsed.TotalSeconds; outLog = $outLog; errLog = $errLog }
    # 0 = installed; -1978335189 = already installed / no applicable update.
    return (@(0, -1978335189, -1978335135) -contains $code)
}

try {
    # ------------------------------------------------------------------
    # 1. Download + install VS 2022 Build Tools (x64 native tools).
    # ------------------------------------------------------------------
    $vsExe = Join-Path $setup 'vs_buildtools.exe'
    $wdkExe = Join-Path $setup 'wdksetup.exe'
    $sdkExe = Join-Path $setup 'winsdksetup.exe'
    Download 'https://aka.ms/vs/17/release/vs_buildtools.exe' $vsExe 'VS 2022 Build Tools bootstrapper'

    # NOTE: do not pass `--log` to vs_buildtools.exe (setup.exe rejects it, exit 87).
    # Default logs land in C:\Windows\SystemTemp\dd_*.log.
    $vsArgs = @(
        '--quiet', '--wait', '--norestart', '--nocache',
        '--add', 'Microsoft.VisualStudio.Workload.VCTools',
        '--add', 'Microsoft.VisualStudio.Component.VC.Tools.x86.x64',
        '--add', 'Microsoft.VisualStudio.Component.Windows11SDK.26100',
        '--includeRecommended'
    ) -join ' '
    Invoke-Installer $vsExe $vsArgs 'VS Build Tools 2022 (x64)' 'C:\Windows\SystemTemp\dd_*.log'
    $vsPath = Find-VsInstall
    if (-not $vsPath) { throw 'VS Build Tools installation completed but VsDevCmd.bat was not found' }
    Say "VS installed at $vsPath"

    $clFiles = @(Get-ChildItem -Path $vsPath -Recurse -Filter cl.exe -ErrorAction SilentlyContinue |
            Where-Object { $_.FullName -match 'Hostx64\\x64' } |
            Select-Object -ExpandProperty FullName)
    Say ("cl.exe (Hostx64\x64) found: " + ($clFiles -join '; '))
    Record 'vs-cl-exe' @{ paths = $clFiles }

    # ------------------------------------------------------------------
    # 2. Windows SDK 26100 (only if the VS component did not install it).
    # ------------------------------------------------------------------
    $sdkInclude = 'C:\Program Files (x86)\Windows Kits\10\Include\10.0.26100.0\um\windows.h'
    if (Test-Path $sdkInclude) {
        Say 'Windows SDK 10.0.26100.0 present via VS component'
        Record 'sdk' @{ installed = $true; source = 'vs-component' }
    } else {
        Say 'Windows SDK 26100 not found after VS install; installing via winsdksetup.exe'
        Download 'https://go.microsoft.com/fwlink/?linkid=2338977' $sdkExe 'Windows 11 SDK 26100 bootstrapper'
        Invoke-Installer $sdkExe '/quiet /norestart' 'Windows SDK 26100' 'installer default log'
        if (-not (Test-Path $sdkInclude)) { throw "Windows SDK header missing after install: $sdkInclude" }
        Record 'sdk' @{ installed = $true; source = 'winsdksetup' }
    }

    # ------------------------------------------------------------------
    # 3. WDK 10.0.26100 (non-fatal here; needed for Phase 4 x64 drivers).
    # ------------------------------------------------------------------
    if (-not $SkipWdk) {
        try {
            Download 'https://go.microsoft.com/fwlink/?linkid=2335869' $wdkExe 'WDK 26100 bootstrapper'
            Invoke-Installer $wdkExe '/quiet /norestart' 'WDK 26100' 'installer default log'
        } catch {
            Say ('WDK install failed (non-fatal for Phase 2): ' + $_.Exception.Message)
            Record 'wdk-error' @{ error = $_.Exception.Message }
        }
    } else {
        Say 'WDK skipped (-SkipWdk)'
        Record 'wdk' @{ skipped = $true }
    }

    # ------------------------------------------------------------------
    # 4. Git + Python via winget (best effort, time-limited).
    # ------------------------------------------------------------------
    if (-not $SkipWingetPackages) {
        Invoke-WingetPackage 'Git.Git' 'git' 420 | Out-Null
        Invoke-WingetPackage 'Python.Python.3.12' 'python' 420 | Out-Null
    } else {
        Say 'winget packages skipped (-SkipWingetPackages)'
    }

    # ------------------------------------------------------------------
    # 5. Verification snapshot.
    # ------------------------------------------------------------------
    $env:Path = [Environment]::GetEnvironmentVariable('Path', 'Machine') + ';' +
                [Environment]::GetEnvironmentVariable('Path', 'User')
    $gitCmd = Get-Command git.exe -ErrorAction SilentlyContinue | Select-Object -First 1
    $pythonCmd = Get-Command python.exe -ErrorAction SilentlyContinue | Select-Object -First 1
    $gitExe = if ($gitCmd) { $gitCmd.Source } else { $null }
    $pythonExe = if ($pythonCmd) { $pythonCmd.Source } else { $null }

    $kmInclude = 'C:\Program Files (x86)\Windows Kits\10\Include\10.0.26100.0\km\wdm.h'
    $wdfInclude = @(Get-ChildItem -Path 'C:\Program Files (x86)\Windows Kits\10\Include' -Recurse -Filter Wdf.h -ErrorAction SilentlyContinue |
            Select-Object -First 3 -ExpandProperty FullName)
    $kitDirs = @(Get-ChildItem -Path 'C:\Program Files (x86)\Windows Kits\10\Include' -Directory -ErrorAction SilentlyContinue |
            Select-Object -ExpandProperty Name)

    $ver = [ordered]@{
        osBuild            = [Environment]::OSVersion.Version.ToString()
        vsPath             = $vsPath
        clExe              = $clFiles
        sdkIncludePresent  = (Test-Path $sdkInclude)
        kmWdmHeaderPresent = (Test-Path $kmInclude)
        wdfHeaders         = $wdfInclude
        kitIncludeDirs     = $kitDirs
        gitExe             = $gitExe
        pythonExe          = $pythonExe
        diskFreeGB         = [math]::Round((Get-PSDrive C).Free / 1GB, 2)
    }
    Record 'verify' $ver
    Say ("verify: cl={0} sdk={1} wdm={2} wdf={3} git={4} python={5} freeGB={6}" -f `
            $clFiles.Count, $ver.sdkIncludePresent, $ver.kmWdmHeaderPresent, $wdfInclude.Count, $gitExe, $pythonExe, $ver.diskFreeGB)

    if (-not $clFiles.Count) { throw 'verification: MSVC x64 cl.exe not found' }
    if (-not $ver.sdkIncludePresent) { throw 'verification: SDK um\windows.h missing' }
    $script:report.ok = $true
} catch {
    $script:coreFailed = $true
    $script:report.ok = $false
    $script:report.error = $_.Exception.Message
    Say ('FAILED: ' + $_.Exception.Message)
} finally {
    $script:report.finishedUtc = [DateTime]::UtcNow.ToString('o')
    $reportPath = Join-Path $root 'laptop-provision.json'
    ($script:report | ConvertTo-Json -Depth 8) | Set-Content -Path $reportPath -Encoding UTF8
    Say "report written to $reportPath (ok=$($script:report.ok))"
}
if ($script:coreFailed) { exit 1 } else { exit 0 }
