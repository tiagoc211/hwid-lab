# install-hwiddisk.ps1 - install/uninstall/status for the HwidDisk DiskDrive
# class upper filter (lab/driver/HwidDisk.c).
#   install : copy HwidDisk.sys to System32\drivers, create the boot-start kernel
#             service, write Parameters\Seed, append "HwidDisk" to the DiskDrive
#             class UpperFilters -> reboot required.
#   uninstall: remove "HwidDisk" from UpperFilters, delete the service, try to
#             delete the .sys -> reboot required.
#   status   : service, UpperFilters, file, seed tokens (no raw disk identifiers).
param(
    [ValidateSet('install', 'uninstall', 'status')]
    [string]$Action = 'status',
    [string]$Built = 'C:\ProgramData\hwidlab\driver\HwidDisk.sys',
    [string]$Sys = 'C:\Windows\System32\drivers\HwidDisk.sys',
    [string]$Service = 'HwidDisk',
    [string]$Seed = 'hwidlab-disk-20261226',
    [string]$ClassKey = 'HKLM:\SYSTEM\CurrentControlSet\Control\Class\{4D36E967-E325-11CE-BFC1-08002BE10318}'
)
$ErrorActionPreference = 'Continue'
$svcKey = "HKLM:\SYSTEM\CurrentControlSet\Services\$Service"

function Get-Upper {
    $p = Get-ItemProperty -Path $ClassKey -ErrorAction SilentlyContinue
    if ($null -eq $p -or $null -eq $p.UpperFilters) { return @() }
    return @($p.UpperFilters | Where-Object { $_ -ne '' })
}
function Show-Status {
    $svc = Get-Service -Name $Service -ErrorAction SilentlyContinue
    Write-Output ("service_present=" + [bool]$svc + " service_state=" + $(if ($svc) { [string]$svc.Status } else { 'Absent' }))
    $uf = Get-Upper
    Write-Output ("upper_filters=" + ($uf -join ','))
    Write-Output ("in_upper_filters=" + ($uf -contains $Service))
    Write-Output ("sys_file=" + (Test-Path -LiteralPath $Sys))
    $seedProp = Get-ItemProperty -Path (Join-Path $svcKey 'Parameters') -Name Seed -ErrorAction SilentlyContinue
    Write-Output ("seed_registered=" + ($null -ne $seedProp))
    $st = & sc.exe query $Service 2>&1 | Out-String
    Write-Output ("sc_state_running=" + [bool]($st -match 'RUNNING'))
}

if ($Action -eq 'status') { Show-Status; exit 0 }

$isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
Write-Output ("isAdmin=" + $isAdmin)
if (-not $isAdmin) { exit 1 }

if ($Action -eq 'install') {
    if (-not (Test-Path -LiteralPath $Built)) { Write-Output "built_missing=True"; exit 1 }
    Copy-Item -LiteralPath $Built -Destination $Sys -Force
    # (re)create the boot-start kernel service
    $exists = [bool](Get-Service -Name $Service -ErrorAction SilentlyContinue)
    if ($exists) { & sc.exe delete $Service 2>&1 | Out-Null; Start-Sleep -Milliseconds 500 }
    $out = & sc.exe create $Service type= kernel start= boot binPath= "\SystemRoot\System32\drivers\HwidDisk.sys" DisplayName= "HWID Lab Disk Filter" 2>&1 | Out-String
    Write-Output ("sc_create_rc=" + $LASTEXITCODE)
    New-Item -Path (Join-Path $svcKey 'Parameters') -Force | Out-Null
    Set-ItemProperty -Path (Join-Path $svcKey 'Parameters') -Name Seed -Value $Seed -Type String
    $uf = Get-Upper
    if ($uf -notcontains $Service) { $uf = @($uf) + $Service }
    Set-ItemProperty -Path $ClassKey -Name UpperFilters -Value ([string[]]$uf) -Type MultiString
    Start-Sleep -Milliseconds 300
    $uf2 = Get-Upper
    Write-Output ("upper_filters_after=" + ($uf2 -join ','))
    Write-Output ("upper_filters_ok=" + ($uf2 -contains $Service -and ($uf2 -join ',') -eq ($uf -join ',')))
    Write-Output ("sys_file_after=" + (Test-Path -LiteralPath $Sys))
    Write-Output ("reboot_required=True")
    exit 0
}

if ($Action -eq 'uninstall') {
    $uf = @(Get-Upper | Where-Object { $_ -ne $Service })
    if ($uf.Count -eq 0) {
        Remove-ItemProperty -Path $ClassKey -Name UpperFilters -ErrorAction SilentlyContinue
    } else {
        Set-ItemProperty -Path $ClassKey -Name UpperFilters -Value ([string[]]$uf) -Type MultiString
    }
    Start-Sleep -Milliseconds 300
    $uf2 = @(Get-Upper)
    Write-Output ("upper_filters_after=" + ($uf2 -join ','))
    Write-Output ("removed_from_upper=" + (-not ($uf2 -contains $Service)))
    & sc.exe delete $Service 2>&1 | Out-Null
    Write-Output ("sc_delete_rc=" + $LASTEXITCODE)
    Remove-Item -LiteralPath $Sys -Force -ErrorAction SilentlyContinue
    Write-Output ("sys_file_after=" + (Test-Path -LiteralPath $Sys))
    Write-Output ("service_present_after=" + [bool](Get-Service -Name $Service -ErrorAction SilentlyContinue))
    Write-Output ("reboot_required=True")
    exit 0
}
