# build-hwidctl.ps1 - compile HwidCtl.cpp with MSVC (ARM64) in the guest and run selftest.
# Prerequisite: lab/provision-toolchain.ps1 has run in this VM and the source is
# pushed to C:\ProgramData\hwidlab\HwidCtl.cpp, e.g.:
#   ./vmctl push --vm work lab/HwidCtl.cpp 'C:\ProgramData\hwidlab\HwidCtl.cpp'
#   ./vmctl run-ps --vm work --timeout 600 --label build-hwidctl lab/build-hwidctl.ps1
# Exits nonzero if the build or any check fails. Output is plain text (logged by vmctl).
[CmdletBinding()]
param()

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
$root = 'C:\ProgramData\hwidlab'
$src = Join-Path $root 'HwidCtl.cpp'
$exe = Join-Path $root 'hwidctl.exe'
$obj = Join-Path $root 'hwidctl.obj'

if (-not (Test-Path $src)) { throw "source not found: $src (push lab/HwidCtl.cpp there first)" }

$vswhere = 'C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe'
if (-not (Test-Path $vswhere)) { throw "vswhere.exe not found at $vswhere" }
$vsPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.ARM64 -property installationPath | Select-Object -First 1
if (-not $vsPath) { throw 'Visual Studio with Microsoft.VisualStudio.Component.VC.Tools.ARM64 not found' }
$devcmd = Join-Path $vsPath 'Common7\Tools\VsDevCmd.bat'
if (-not (Test-Path $devcmd)) { throw "VsDevCmd.bat not found under $vsPath" }

if (Test-Path $exe) { Remove-Item -Force $exe }
if (Test-Path $obj) { Remove-Item -Force $obj }

Write-Output "== build =="
$clArgs = '/nologo /std:c++17 /EHsc /W4 /WX /O2 "' + $src + '" /Fe:"' + $exe + '" /Fo:"' + $obj + '"'
$cmdline = 'call "' + $devcmd + '" -arch=arm64 -host_arch=arm64 -no_logo && cl ' + $clArgs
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

Write-Output 'SUMMARY: HwidCtl.cpp built with MSVC for ARM64; selftest + read-only status passed'
