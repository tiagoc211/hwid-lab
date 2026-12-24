# build-hwidctl.ps1 - compile HwidCtl.cpp with MSVC in the guest / real laptop and run selftest.
# Prerequisites: lab/provision-toolchain.ps1 (VM) or lab/laptop/provision-laptop.ps1 (x64 laptop).
#
# ARM64 VM (default):
#   ./vmctl push --vm work lab/HwidCtl.cpp 'C:\ProgramData\hwidlab\HwidCtl.cpp'
#   ./vmctl run-ps --vm work --timeout 600 --label build-hwidctl lab/build-hwidctl.ps1
# x64 real hardware (elevated PowerShell):
#   Copy-Item C:\hwid-lab\lab\HwidCtl.cpp C:\ProgramData\hwidlab\HwidCtl.cpp -Force
#   powershell -NoProfile -ExecutionPolicy Bypass -File C:\hwid-lab\lab\build-hwidctl.ps1 -Arch x64
# Exits nonzero if the build or any check fails. Output is plain text (logged by vmctl).
[CmdletBinding()]
param(
    [ValidateSet('arm64', 'x64')]
    [string]$Arch = 'arm64',
    [string]$Root = 'C:\ProgramData\hwidlab'
)

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
$root = $Root
$src = Join-Path $root 'HwidCtl.cpp'
$exe = Join-Path $root 'hwidctl.exe'
$obj = Join-Path $root 'hwidctl.obj'

if (-not (Test-Path $src)) { throw "source not found: $src (push/copy lab/HwidCtl.cpp there first)" }

if ($Arch -eq 'x64') {
    $vcComponent = 'Microsoft.VisualStudio.Component.VC.Tools.x86.x64'
    $targetArch = 'x64'
    $hostArch = 'x64'
} else {
    $vcComponent = 'Microsoft.VisualStudio.Component.VC.Tools.ARM64'
    $targetArch = 'arm64'
    $hostArch = 'arm64'
}

$vswhere = 'C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe'
if (-not (Test-Path $vswhere)) { throw "vswhere.exe not found at $vswhere" }
$vsPath = & $vswhere -latest -products * -requires $vcComponent -property installationPath | Select-Object -First 1
if (-not $vsPath) { throw "Visual Studio with $vcComponent not found" }
$devcmd = Join-Path $vsPath 'Common7\Tools\VsDevCmd.bat'
if (-not (Test-Path $devcmd)) { throw "VsDevCmd.bat not found under $vsPath" }

if (Test-Path $exe) { Remove-Item -Force $exe }
if (Test-Path $obj) { Remove-Item -Force $obj }

Write-Output "== build ($Arch) =="
$clArgs = '/nologo /std:c++17 /EHsc /W4 /WX /O2 "' + $src + '" /Fe:"' + $exe + '" /Fo:"' + $obj + '"'
$cmdline = 'call "' + $devcmd + '" -arch=' + $targetArch + ' -host_arch=' + $hostArch + ' -no_logo && cl ' + $clArgs
& cmd.exe /c $cmdline
if ($LASTEXITCODE -ne 0) { throw "cl failed with exit code $LASTEXITCODE" }
if (-not (Test-Path $exe)) { throw 'hwidctl.exe was not produced' }
Write-Output ("built: {0} ({1} bytes)" -f $exe, (Get-Item $exe).Length)

Write-Output "== selftest =="
& $exe selftest
if ($LASTEXITCODE -ne 0) { throw "selftest failed with exit code $LASTEXITCODE" }

Write-Output "== version =="
& $exe version
if ($LASTEXITCODE -ne 0) { throw "version failed with exit code $LASTEXITCODE" }

Write-Output "== status (read-only) =="
& $exe status
if ($LASTEXITCODE -ne 0) { throw "status failed with exit code $LASTEXITCODE" }

Write-Output "== status --json =="
& $exe status --json
if ($LASTEXITCODE -ne 0) { throw "status --json failed with exit code $LASTEXITCODE" }

Write-Output ("SUMMARY: HwidCtl.cpp built with MSVC for {0}; selftest + read-only status passed" -f $Arch)
