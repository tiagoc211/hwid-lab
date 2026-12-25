# Stage smbios.efi on the ESP as a one-shot firmware boot application
# (bcdedit copy of {bootmgr} + path override) and write the config file.
# The app runs once on the next boot, then {fwbootmgr} bootsequence is consumed.
# -Mode probe|patch, -Seed <text>, -Fields <decimal bitmask> (optional),
# -Chain skip (diagnostic: app writes its report and returns to the firmware
# instead of chainloading Windows; recovery is `vmctl stop --vm work --kill`
# followed by `vmctl start --vm work`, because bootsequence is already consumed).
param(
    [string]$Mode = 'probe',
    [string]$Seed = 'phase3-lab07-vm',
    [string]$Fields = '',
    [string]$Chain = ''
)
$ErrorActionPreference = 'Stop'
$uefiDir = 'C:\ProgramData\hwidlab\uefi'
$desc = 'HWID Lab UEFI SMBIOS'

& mountvol S: /s
if ($LASTEXITCODE -ne 0) { throw "mountvol /s failed: $LASTEXITCODE" }
try {
    New-Item -ItemType Directory -Force -Path 'S:\EFI\hwidlab' | Out-Null
    Copy-Item (Join-Path $uefiDir 'smbios.efi') 'S:\EFI\hwidlab\smbios.efi' -Force
    foreach ($f in 'smbios-report.txt', 'smbios-raw-before.bin', 'smbios-raw-after.bin', 'smbios-chainload-failed.txt') {
        Remove-Item (Join-Path 'S:\EFI\hwidlab' $f) -ErrorAction SilentlyContinue
    }
    Remove-Item 'S:\startup.nsh' -ErrorAction SilentlyContinue
    $cfg = "mode=$Mode`r`nseed=$Seed`r`n"
    if ($Fields -ne '') { $cfg += "fields=$Fields`r`n" }
    if ($Chain -eq 'skip') { $cfg += "chain=skip`r`n" }
    [IO.File]::WriteAllText('S:\EFI\hwidlab\smbios-config.txt', $cfg, [Text.Encoding]::ASCII)
    Get-ChildItem 'S:\EFI\hwidlab' | Select-Object Name, Length | Format-Table -AutoSize | Out-String | Write-Output
    Write-Output ("config: " + $cfg.Trim() -replace "`r`n", ' | ')
} finally {
    & mountvol S: /d
}

# Reuse an existing entry with our description, else copy {bootmgr}.
$fw = & bcdedit.exe /enum firmware
$id = $null; $cur = $null
foreach ($line in $fw) {
    if ($line -match '^\s*identifier\s+(\{[0-9a-fA-F\-]+\})') { $cur = $Matches[1] }
    elseif ($line -match ('^\s*description\s+' + [regex]::Escape($desc) + '\s*$')) { $id = $cur; break }
}
if (-not $id) {
    $out = (& bcdedit.exe /copy '{bootmgr}' /d $desc) -join "`n"
    Write-Output $out
    if ($LASTEXITCODE -ne 0) { throw 'bcdedit /copy failed' }
    if ($out -notmatch '(\{[0-9a-fA-F\-]{36}\})') { throw "could not parse new id from: $out" }
    $id = $Matches[1]
    & bcdedit.exe /set $id path '\EFI\hwidlab\smbios.efi'
    if ($LASTEXITCODE -ne 0) { throw 'bcdedit /set path failed' }
}
Write-Output "entry: $id"
& bcdedit.exe /enum $id
& bcdedit.exe /set '{fwbootmgr}' bootsequence $id
if ($LASTEXITCODE -ne 0) { throw 'bcdedit bootsequence failed' }
& bcdedit.exe /enum '{fwbootmgr}'
Write-Output '--- firmware entries mentioning HWID ---'
& bcdedit.exe /enum firmware | Select-String -Pattern 'HWID Lab UEFI' -Context 2,2
