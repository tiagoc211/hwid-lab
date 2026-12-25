# Dump the raw Windows SMBIOS firmware table (RawSMBIOSData via
# GetSystemFirmwareTable('RSMB')) to C:\ProgramData\hwidlab\uefi\out\windows-smbios-raw.bin.
# Read-only: asks Windows for what it accepted from the firmware.
$ErrorActionPreference = 'Stop'
$outDir = 'C:\ProgramData\hwidlab\uefi\out'
New-Item -ItemType Directory -Force -Path $outDir | Out-Null
Add-Type -TypeDefinition @"
using System;
using System.Runtime.InteropServices;
public static class FwTable {
  [DllImport("kernel32.dll", SetLastError=true)]
  public static extern uint GetSystemFirmwareTable(uint provider, uint id, byte[] buf, uint size);
}
"@
$size = [FwTable]::GetSystemFirmwareTable(0x52534D42, 0, $null, 0)
if ($size -eq 0) { throw "GetSystemFirmwareTable size failed" }
$buf = New-Object byte[] $size
$got = [FwTable]::GetSystemFirmwareTable(0x52534D42, 0, $buf, $size)
if ($got -ne $size) { throw "got=$got size=$size" }
$out = Join-Path $outDir 'windows-smbios-raw.bin'
[IO.File]::WriteAllBytes($out, $buf)
Write-Output "size=$size got=$got"
