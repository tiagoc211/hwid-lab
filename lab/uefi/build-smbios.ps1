# Compile SmbiosUefi.c as a freestanding UEFI application (MSVC, no CRT/EDK2).
# Default: C:\ProgramData\hwidlab\uefi\smbios.c -> C:\ProgramData\hwidlab\uefi\smbios.efi (ARM64).
# Push the source to C:\ProgramData\hwidlab\uefi\smbios.c first.
# -Arch x64 builds the same source for the real x64 laptop firmware later
# (pass -Out to keep it apart from the ARM64 image).
param(
    [string]$Src = 'C:\ProgramData\hwidlab\uefi\smbios.c',
    [string]$Out = 'C:\ProgramData\hwidlab\uefi\smbios.efi',
    [ValidateSet('arm64', 'x64')][string]$Arch = 'arm64'
)
$ErrorActionPreference = 'Stop'
if ($Arch -eq 'x64') {
    $req = 'Microsoft.VisualStudio.Component.VC.Tools.x86.x64'
    $vsArch = 'x64'
    $machine = 'X64'
} else {
    $req = 'Microsoft.VisualStudio.Component.VC.Tools.ARM64'
    $vsArch = 'arm64'
    $machine = 'ARM64'
}
$vswhere = 'C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe'
$vsPath = & $vswhere -latest -products * -requires $req -property installationPath | Select-Object -First 1
if (-not $vsPath) { throw "VS $Arch tools not found" }
$devcmd = Join-Path $vsPath 'Common7\Tools\VsDevCmd.bat'
$obj = [IO.Path]::ChangeExtension($Out, '.obj')
if (Test-Path $Out) { Remove-Item -Force $Out }
$cl = '/nologo /c /GS- /Od /Oi- /W4 /WX /Zl "' + $Src + '" /Fo:"' + $obj + '"'
$cmdline = 'call "' + $devcmd + '" -arch=' + $vsArch + ' -host_arch=' + $vsArch + ' -no_logo && cl ' + $cl
& cmd.exe /c $cmdline
if ($LASTEXITCODE -ne 0) { throw "cl failed: $LASTEXITCODE" }
$lnk = '/NOLOGO /SUBSYSTEM:EFI_APPLICATION /ENTRY:UefiMain /NODEFAULTLIB /FIXED:NO /MACHINE:' + $machine + ' /OUT:"' + $Out + '" "' + $obj + '"'
$cmdline2 = 'call "' + $devcmd + '" -arch=' + $vsArch + ' -host_arch=' + $vsArch + ' -no_logo && link ' + $lnk
& cmd.exe /c $cmdline2
if ($LASTEXITCODE -ne 0) { throw "link failed: $LASTEXITCODE" }
Write-Output ("built {0} ({1} bytes)" -f $Out, (Get-Item $Out).Length)
