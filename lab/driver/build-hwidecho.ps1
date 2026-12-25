# Build the minimal KMDF driver lab/driver/HwidEcho.c in the work guest with
# MSVC + WDK 10.0.26100 (KMDF 1.17). Push HwidEcho.c to
# C:\ProgramData\hwidlab\driver\HwidEcho.c first.
# -Arch arm64 builds for the work VM; -Arch x64 builds for the HP OMEN laptop.
param(
    [string]$Src = 'C:\ProgramData\hwidlab\driver\HwidEcho.c',
    [string]$Out = 'C:\ProgramData\hwidlab\driver\HwidEcho.sys',
    [ValidateSet('arm64', 'x64')][string]$Arch = 'arm64',
    [string]$WdkRoot = 'C:\Program Files (x86)\Windows Kits\10',
    [string]$SdkVer = '10.0.26100.0',
    [string]$KmdfVer = '1.17'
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
$wdfInclude = Join-Path $WdkRoot "Include\wdf\kmdf\$KmdfVer"
$kmLib = Join-Path $WdkRoot "Lib\$SdkVer\km\$Arch"
$wdfLib = Join-Path $WdkRoot "Lib\wdf\kmdf\$Arch\$KmdfVer"
foreach ($p in $kmInclude, $wdfInclude, $kmLib, $wdfLib) {
    if (-not (Test-Path $p)) { throw "WDK path missing: $p" }
}
$obj = [IO.Path]::ChangeExtension($Out, '.obj')
if (Test-Path $Out) { Remove-Item -Force $Out }
$cl = '/nologo /c /GS- /Od /W4 /WX /Zl ' + $defs +
    ' /I"' + $kmInclude + '" /I"' + $wdfInclude + '" /Fo:"' + $obj + '" "' + $Src + '"'
$cmdline = 'call "' + $devcmd + '" -arch=' + $vsArch + ' -host_arch=' + $vsArch + ' -no_logo && cl ' + $cl
& cmd.exe /c $cmdline
if ($LASTEXITCODE -ne 0) { throw "cl failed: $LASTEXITCODE" }
# WdfDriverEntry.lib(stub.obj) references __security_init_cookie, provided
# by the WDK's kernel GS support library.
if ($Arch -eq 'x64') { $gsLib = 'BufferOverflowK.lib' } else { $gsLib = 'bufferoverflowfastfailk.lib' }
$lnk = '/NOLOGO /DRIVER /SUBSYSTEM:NATIVE /ENTRY:FxDriverEntry /MACHINE:' + $machine +
    ' /LIBPATH:"' + $kmLib + '" /LIBPATH:"' + $wdfLib + '" /OUT:"' + $Out + '" "' + $obj + '"' +
    ' WdfDriverEntry.lib WdfLdr.lib ntoskrnl.lib wdmsec.lib ' + $gsLib
$cmdline2 = 'call "' + $devcmd + '" -arch=' + $vsArch + ' -host_arch=' + $vsArch + ' -no_logo && link ' + $lnk
& cmd.exe /c $cmdline2
if ($LASTEXITCODE -ne 0) { throw "link failed: $LASTEXITCODE" }
Write-Output ("built {0} ({1} bytes)" -f $Out, (Get-Item $Out).Length)
