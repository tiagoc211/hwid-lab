# build-inventory.ps1 - compile Inventory.cpp with MSVC (ARM64) in the guest and run tests.
# Prerequisite: lab/provision-toolchain.ps1 has run in this VM and the source is
# pushed to C:\ProgramData\hwidlab\Inventory.cpp, e.g.:
#   ./vmctl push --vm work lab/Inventory.cpp 'C:\ProgramData\hwidlab\Inventory.cpp'
#   ./vmctl run-ps --vm work --timeout 600 --label build-inventory lab/build-inventory.ps1
# Exits nonzero if the build or any check fails. Output is plain text (logged by vmctl).
[CmdletBinding()]
param([int]$Counts = 10)

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
$root = 'C:\ProgramData\hwidlab'
$src = Join-Path $root 'Inventory.cpp'
$exe = Join-Path $root 'inventory.exe'
$obj = Join-Path $root 'inventory.obj'

if (-not (Test-Path $src)) { throw "source not found: $src (push lab/Inventory.cpp there first)" }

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
if (-not (Test-Path $exe)) { throw 'inventory.exe was not produced' }
Write-Output ("built: {0} ({1} bytes)" -f $exe, (Get-Item $exe).Length)

Write-Output "== self-test =="
& $exe --self-test
if ($LASTEXITCODE -ne 0) { throw "--self-test failed with exit code $LASTEXITCODE" }

Write-Output "== fixture =="
& $exe --fixture
if ($LASTEXITCODE -ne 0) { throw "--fixture failed with exit code $LASTEXITCODE" }

Write-Output "== counts x$Counts =="
$seen = @()
for ($i = 1; $i -le $Counts; $i++) {
    $line = & $exe --counts
    $rc = $LASTEXITCODE
    Write-Output ("[{0}] rc={1} {2}" -f $i, $rc, $line)
    if ($rc -ne 0) { throw "--counts run $i failed with exit code $rc" }
    $seen += [string]$line
}
$unique = @($seen | Sort-Object -Unique)
if ($unique.Count -ne 1) { throw "counts output was not stable across $Counts runs ($($unique.Count) variants)" }
Write-Output ("SUMMARY: Inventory.cpp built with MSVC for ARM64; self-test + fixture passed; --counts stable across {0} runs" -f $Counts)
