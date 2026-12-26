# Build the DiskDrive upper-filter driver lab/driver/HwidDisk.c in the work
# guest with MSVC + WDK 10.0.26100 (plain WDM, no KMDF/WDF libs).
# Push HwidDisk.c to C:\ProgramData\hwidlab\driver\HwidDisk.c first.
# -Arch arm64 builds for the work VM; -Arch x64 builds for the HP OMEN laptop.
param(
    [string]$Src = 'C:\ProgramData\hwidlab\driver\HwidDisk.c',
    [string]$Out = 'C:\ProgramData\hwidlab\driver\HwidDisk.sys',
    [ValidateSet('arm64', 'x64')][string]$Arch = 'arm64',
    [string]$WdkRoot = 'C:\Program Files (x86)\Windows Kits\10',
    [string]$SdkVer = '10.0.26100.0'
)
$ErrorActionPreference = 'Stop'
if ($Arch -eq 'x64') {
    $req = 'Microsoft.VisualStudio.Component.VC.Tools.x86.x64'
    $vsArch = 'x64'
    $machine = 'X64'
    $defs = '/D_AMD64_ /DAMD64 /D_WIN64'
} else {
    $req = 'Microsoft.VisualStudio.Component.VC.Tools.ARM64'
    $vsArch = 'arm64'
    $machine = 'ARM64'
    $defs = '/D_ARM64_ /DARM64 /D_WIN64'
}
$vswhere = 'C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe'
$vsPath = & $vswhere -latest -products * -requires $req -property installationPath | Select-Object -First 1
if (-not $vsPath) { throw "VS $Arch tools not found" }
$devcmd = Join-Path $vsPath 'Common7\Tools\VsDevCmd.bat'
$kmInclude = Join-Path $WdkRoot "Include\$SdkVer\km"
$sharedInclude = Join-Path $WdkRoot "Include\$SdkVer\shared"
$kmLib = Join-Path $WdkRoot "Lib\$SdkVer\km\$Arch"
foreach ($p in $kmInclude, $sharedInclude, $kmLib) {
    if (-not (Test-Path $p)) { throw "WDK path missing: $p" }
}
$obj = [IO.Path]::ChangeExtension($Out, '.obj')
if (Test-Path $Out) { Remove-Item -Force $Out }
$cl = '/nologo /c /GS- /Od /W4 /WX /Zl ' + $defs +
    ' /I"' + $kmInclude + '" /I"' + $sharedInclude + '" /Fo:"' + $obj + '" "' + $Src + '"'
$cmdline = 'call "' + $devcmd + '" -arch=' + $vsArch + ' -host_arch=' + $vsArch + ' -no_logo && cl ' + $cl
& cmd.exe /c $cmdline
if ($LASTEXITCODE -ne 0) { throw "cl failed: $LASTEXITCODE" }
$lnk = '/NOLOGO /DRIVER /SUBSYSTEM:NATIVE /ENTRY:DriverEntry /MACHINE:' + $machine +
    ' /LIBPATH:"' + $kmLib + '" /OUT:"' + $Out + '" "' + $obj + '" ntoskrnl.lib'
$cmdline2 = 'call "' + $devcmd + '" -arch=' + $vsArch + ' -host_arch=' + $vsArch + ' -no_logo && link ' + $lnk
& cmd.exe /c $cmdline2
if ($LASTEXITCODE -ne 0) { throw "link failed: $LASTEXITCODE" }
Write-Output ("built {0} ({1} bytes)" -f $Out, (Get-Item $Out).Length)
