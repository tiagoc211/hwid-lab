# provision-toolchain.ps1 - provision the Windows ARM64 driver/dev toolchain.
# Run inside a lab VM as an elevated user (vmctl exec/run-ps runs as SYSTEM):
#   ./vmctl run-ps --vm base --timeout 3000 lab/provision-toolchain.ps1
#
# Installs (from Microsoft only):
#   - Visual Studio 2022 Build Tools: Desktop development with C++ workload,
#     MSVC ARM64 + x86/x64 toolsets, Windows 11 SDK 26100
#   - Windows 11 SDK 26100 (fallback if the VS component did not install it)
#   - Windows Driver Kit 10.0.26100.6584 (ARM64 supported since 26100.1)
#
# Also freezes Windows Update on the image so the golden base stays deterministic.
# Idempotent-ish: existing installers are reused from C:\ProgramData\hwidlab\setup.
[CmdletBinding()]
param()

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
$root = 'C:\ProgramData\hwidlab'
$setup = Join-Path $root 'setup'
New-Item -ItemType Directory -Force -Path $setup | Out-Null
$report = [ordered]@{ schema = 1; startedUtc = [DateTime]::UtcNow.ToString('o'); steps = @() }
$script:failed = $false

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
    Invoke-WebRequest -Uri $url -OutFile $dest -UseBasicParsing -TimeoutSec 600
    Say "$label downloaded: $((Get-Item $dest).Length) bytes in $([int]$sw.Elapsed.TotalSeconds)s"
}

function Invoke-Installer([string]$exe, [string]$argLine, [string]$label, [string]$logFile) {
    Say "running $label ..."
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $p = Start-Process -FilePath $exe -ArgumentList $argLine -PassThru -Wait -WindowStyle Hidden
    $code = $p.ExitCode
    Say "$label finished: exit=$code elapsed=$([int]$sw.Elapsed.TotalSeconds)s"
    Record $label @{ exe = $exe; args = $argLine; exitCode = $code; elapsedSeconds = [int]$sw.Elapsed.TotalSeconds; log = $logFile }
    # 0 = success, 3010/1641 = success but reboot required.
    if (@(0, 3010, 1641) -notcontains $code) { throw "$label failed with exit code $code (log: $logFile)" }
    return $code
}

function Find-VsInstall {
    $candidates = @(
        'C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools',
        'C:\Program Files\Microsoft Visual Studio\2022\BuildTools',
        'C:\Program Files (x86)\Microsoft Visual Studio\2022\Community',
        'C:\Program Files\Microsoft Visual Studio\2022\Community'
    )
    foreach ($c in $candidates) { if (Test-Path (Join-Path $c 'Common7\Tools\VsDevCmd.bat')) { return $c } }
    $vswhere = 'C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe'
    if (Test-Path $vswhere) {
        $found = & $vswhere -latest -products * -property installationPath 2>$null | Select-Object -First 1
        if ($found -and (Test-Path (Join-Path $found 'Common7\Tools\VsDevCmd.bat'))) { return $found }
    }
    return $null
}

try {
    # ------------------------------------------------------------------
    # 0. Freeze Windows Update on the golden image (deterministic base).
    # ------------------------------------------------------------------
    Say 'freezing Windows Update services on this image'
    foreach ($svc in @('wuauserv', 'UsoSvc', 'WaaSMedicSvc', 'DoSvc')) {
        try { Stop-Service -Name $svc -Force -ErrorAction SilentlyContinue } catch {}
        $k = "HKLM:\SYSTEM\CurrentControlSet\Services\$svc"
        if (Test-Path $k) { try { Set-ItemProperty -Path $k -Name Start -Value 4 -Type DWord -ErrorAction Stop } catch { Say "could not disable $svc ($($_.Exception.Message))" } }
    }
    $au = 'HKLM:\SOFTWARE\Policies\Microsoft\Windows\WindowsUpdate\AU'
    New-Item -Path $au -Force | Out-Null
    Set-ItemProperty -Path $au -Name NoAutoUpdate -Value 1 -Type DWord
    Say 'Windows Update disabled (services Start=4, NoAutoUpdate=1)'

    # ------------------------------------------------------------------
    # 1. Download installers (Microsoft URLs only).
    # ------------------------------------------------------------------
    $vsExe = Join-Path $setup 'vs_buildtools.exe'
    $wdkExe = Join-Path $setup 'wdksetup.exe'
    $sdkExe = Join-Path $setup 'winsdksetup.exe'
    Download 'https://aka.ms/vs/17/release/vs_buildtools.exe' $vsExe 'VS 2022 Build Tools bootstrapper'
    Download 'https://go.microsoft.com/fwlink/?linkid=2335869' $wdkExe 'WDK 26100 bootstrapper'
    Download 'https://go.microsoft.com/fwlink/?linkid=2338977' $sdkExe 'Windows 11 SDK 26100 bootstrapper'

    # ------------------------------------------------------------------
    # 2. Visual Studio 2022 Build Tools (ARM64 host native + x64 cross).
    # ------------------------------------------------------------------
    # NOTE: do not pass `--log` to vs_buildtools.exe. The 17.14 bootstrapper
    # forwards it to setup.exe, whose parser rejects it ("Option 'log' is
    # unknown", exit 87). Default logs: C:\Windows\SystemTemp\dd_*.log.
    $vsArgs = @(
        '--quiet', '--wait', '--norestart', '--nocache',
        '--add', 'Microsoft.VisualStudio.Workload.VCTools',
        '--add', 'Microsoft.VisualStudio.Component.VC.Tools.ARM64',
        '--add', 'Microsoft.VisualStudio.Component.VC.Tools.x86.x64',
        '--add', 'Microsoft.VisualStudio.Component.Windows11SDK.26100',
        '--includeRecommended'
    ) -join ' '
    Invoke-Installer $vsExe $vsArgs 'VS Build Tools 2022' 'C:\Windows\SystemTemp (dd_*.log)' | Out-Null
    $vsPath = Find-VsInstall
    if (-not $vsPath) { throw 'VS Build Tools installation completed but VsDevCmd.bat was not found' }
    Say "VS installed at $vsPath"

    # Compiler sanity: list cl.exe locations.
    $clFiles = @(Get-ChildItem -Path $vsPath -Recurse -Filter cl.exe -ErrorAction SilentlyContinue | Select-Object -ExpandProperty FullName)
    Say ("cl.exe found: " + ($clFiles -join '; '))
    Record 'vs-cl-exe' @{ paths = $clFiles }

    # ------------------------------------------------------------------
    # 3. Windows SDK 26100 (only if VS component did not install it).
    # ------------------------------------------------------------------
    $sdkInclude = 'C:\Program Files (x86)\Windows Kits\10\Include\10.0.26100.0\um\windows.h'
    if (Test-Path $sdkInclude) {
        Say 'Windows SDK 10.0.26100.0 present via VS component'
        Record 'sdk' @{ installed = $true; source = 'vs-component' }
    } else {
        Say 'Windows SDK 26100 not found after VS install; installing via winsdksetup.exe'
        Invoke-Installer $sdkExe '/quiet /norestart' 'Windows SDK 26100' 'installer default log' | Out-Null
        if (-not (Test-Path $sdkInclude)) { throw "Windows SDK header missing after install: $sdkInclude" }
        Record 'sdk' @{ installed = $true; source = 'winsdksetup' }
    }

    # ------------------------------------------------------------------
    # 4. WDK 10.0.26100.6584.
    # ------------------------------------------------------------------
    Invoke-Installer $wdkExe '/quiet /norestart' 'WDK 26100' 'installer default log' | Out-Null

    # ------------------------------------------------------------------
    # 5. Verification snapshot.
    # ------------------------------------------------------------------
    $kmInclude = 'C:\Program Files (x86)\Windows Kits\10\Include\10.0.26100.0\km\wdm.h'
    $wdfInclude = Get-ChildItem -Path 'C:\Program Files (x86)\Windows Kits\10\Include' -Recurse -Filter Wdf.h -ErrorAction SilentlyContinue | Select-Object -First 3 -ExpandProperty FullName
    $wdkVsix = Get-ChildItem -Path $vsPath -Recurse -Filter '*WindowsKernelModeDriver*' -ErrorAction SilentlyContinue | Select-Object -First 5 -ExpandProperty FullName
    $kitDirs = @(Get-ChildItem -Path 'C:\Program Files (x86)\Windows Kits\10\Include' -Directory -ErrorAction SilentlyContinue | Select-Object -ExpandProperty Name)

    $ver = [ordered]@{
        os = (Get-CimInstance Win32_OperatingSystem).Version
        build = [Environment]::OSVersion.Version.ToString()
        ps = $PSVersionTable.PSVersion.ToString()
        vsPath = $vsPath
        clExe = $clFiles
        sdkIncludePresent = (Test-Path $sdkInclude)
        kmWdmHeaderPresent = (Test-Path $kmInclude)
        wdfHeaders = $wdfInclude
        wdkVsIntegration = $wdkVsix
        kitIncludeDirs = $kitDirs
        diskFreeGB = [math]::Round((Get-PSDrive C).Free / 1GB, 2)
    }
    Record 'verify' $ver
    Say ("verify: wdm.h={0} Wdf.h={1} wdkVsix={2} kitDirs={3} freeGB={4}" -f $ver.kmWdmHeaderPresent, $wdfInclude.Count, $wdkVsix.Count, ($kitDirs -join ','), $ver.diskFreeGB)

    if (-not $ver.sdkIncludePresent) { throw 'verification: SDK um\windows.h missing' }
    if (-not $ver.kmWdmHeaderPresent) { throw 'verification: WDK km\wdm.h missing' }
    if (-not $ver.wdfHeaders) { throw 'verification: no Wdf.h found under Windows Kits Include' }

    $script:report.ok = $true
} catch {
    $script:failed = $true
    $script:report.ok = $false
    $script:report.error = $_.Exception.Message
    Say ("FAILED: " + $_.Exception.Message)
} finally {
    $script:report.finishedUtc = [DateTime]::UtcNow.ToString('o')
    $reportPath = Join-Path $root 'toolchain-report.json'
    ($script:report | ConvertTo-Json -Depth 8) | Set-Content -Path $reportPath -Encoding UTF8
    Say "report written to $reportPath (ok=$($script:report.ok))"
}
if ($script:failed) { exit 1 } else { exit 0 }
