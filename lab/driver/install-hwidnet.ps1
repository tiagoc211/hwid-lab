# install-hwidnet.ps1 - install/uninstall/status for the HwidNet NDIS 6
# lightweight filter (lab/driver/HwidNet.c, HwidNet.inf).
#   install  : copy HwidNet.inf + signed HwidNet.sys to a package dir, run
#              netcfg -v -l HwidNet.inf -c s -i HWID_HwidNet, write
#              Services\HwidNet\Parameters\Seed. Reboot to bind to adapters.
#   uninstall: netcfg -v -u HWID_HwidNet, remove Seed, try to delete service.
#   status   : tokens only (service, package, seed, adapter class presence).
param(
    [ValidateSet('install', 'uninstall', 'status')]
    [string]$Action = 'status',
    [string]$PkgDir = 'C:\ProgramData\hwidlab\driver\hwidnet-pkg',
    [string]$BuiltSys = 'C:\ProgramData\hwidlab\driver\HwidNet.sys',
    [string]$Seed = 'hwidnet-default',
    [string]$Service = 'HwidNet',
    [string]$ComponentId = 'HWID_HwidNet',
    [string]$NetCfgGuid = '{7E5B2C1D-6F1B-4A0E-9C1D-2B8F3A4D5E60}',
    [string]$Os = '10_GE_ARM64',
    [string]$Pfx = 'C:\ProgramData\hwidlab\driver\hwidlab-test.pfx',
    [string]$PfxPassword = 'hwidlab-test-signing'
)
$ErrorActionPreference = 'Continue'
$svcKey = "HKLM:\SYSTEM\CurrentControlSet\Services\$Service"
$netClass = 'HKLM:\SYSTEM\CurrentControlSet\Control\Network\{4D36E974-E325-11CE-BFC1-08002BE10318}'

function Show-Status {
    $svc = Get-Service -Name $Service -ErrorAction SilentlyContinue
    Write-Output ("service_present=" + [bool]$svc + " service_state=" + $(if ($svc) { [string]$svc.Status } else { 'Absent' }))
    $sp = Get-ItemProperty -Path $svcKey -Name Start -ErrorAction SilentlyContinue
    Write-Output ("service_start_type=" + $(if ($null -ne $sp) { [int]$sp.Start } else { -1 }))
    $inst = $null
    foreach ($k in Get-ChildItem $netClass -ErrorAction SilentlyContinue) {
        $p = Get-ItemProperty $k.PSPath -ErrorAction SilentlyContinue
        if ($k.PSChildName -eq $NetCfgGuid -or $p.ComponentId -eq $ComponentId) { $inst = $k }
    }
    Write-Output ("network_component_installed=" + [bool]$inst)
    if ($inst) {
        $ndi = Get-ItemProperty (Join-Path $inst.PSPath 'Ndi') -ErrorAction SilentlyContinue
        Write-Output ("component_service=" + $ndi.Service + " component_filter_type=" + $ndi.FilterType + " component_filter_run_type=" + $ndi.FilterRunType)
    }
    $seedProp = Get-ItemProperty -Path (Join-Path $svcKey 'Parameters') -Name Seed -ErrorAction SilentlyContinue
    Write-Output ("seed_registered=" + ($null -ne $seedProp))
    Write-Output ("sys_present=" + (Test-Path 'C:\Windows\System32\drivers\HwidNet.sys'))
    $bound = 0
    Get-NetAdapter -IncludeHidden -ErrorAction SilentlyContinue | ForEach-Object {
        $b = Get-NetAdapterBinding -Name $_.Name -ComponentID $ComponentId -ErrorAction SilentlyContinue
        if ($b) { $bound++ }
    }
    Write-Output ("adapters_with_component=" + $bound)
    $st = & sc.exe query $Service 2>&1 | Out-String
    Write-Output ("sc_state_running=" + [bool]($st -match 'RUNNING'))
}

if ($Action -eq 'status') { Show-Status; exit 0 }

$isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
Write-Output ("isAdmin=" + $isAdmin)
if (-not $isAdmin) { exit 1 }

if ($Action -eq 'install') {
    if (-not (Test-Path -LiteralPath $BuiltSys)) { Write-Output "built_missing=True"; exit 1 }
    New-Item -ItemType Directory -Force -Path $PkgDir | Out-Null
    $infSrc = Join-Path $PSScriptRoot 'HwidNet.inf'
    if (-not (Test-Path -LiteralPath $infSrc)) { $infSrc = 'C:\hwid-lab\lab\driver\HwidNet.inf' }
    Copy-Item -LiteralPath $infSrc -Destination (Join-Path $PkgDir 'HwidNet.inf') -Force
    Copy-Item -LiteralPath $BuiltSys -Destination (Join-Path $PkgDir 'HwidNet.sys') -Force
    # NetCfg/SetupAPI requires a signed catalog for third-party network INFs
    # (even under test signing): build HwidNet.cat with Inf2Cat and sign it
    # with the local test cert (trusted in LocalMachine\Root).
    $inf2cat = Get-ChildItem 'C:\Program Files (x86)\Windows Kits\10\bin' -Recurse -Filter 'Inf2Cat.exe' -ErrorAction SilentlyContinue | Sort-Object FullName -Descending | Select-Object -First 1
    $signtool = Get-ChildItem 'C:\Program Files (x86)\Windows Kits\10\bin' -Recurse -Filter 'signtool.exe' -ErrorAction SilentlyContinue | Where-Object { $_.FullName -match '\\x64\\' } | Sort-Object FullName -Descending | Select-Object -First 1
    Write-Output ("inf2cat_found=" + [bool]$inf2cat + " signtool_found=" + [bool]$signtool + " pfx_present=" + (Test-Path -LiteralPath $Pfx))
    if (-not $inf2cat -or -not $signtool -or -not (Test-Path -LiteralPath $Pfx)) { Write-Output "catalog_tools_missing=True"; exit 1 }
    Remove-Item (Join-Path $PkgDir 'HwidNet.cat') -ErrorAction SilentlyContinue
    $i2cOut = & $inf2cat.FullName /driver:$PkgDir /os:$Os 2>&1 | Out-String
    Write-Output ("inf2cat_rc=" + $LASTEXITCODE + " cat_exists=" + (Test-Path (Join-Path $PkgDir 'HwidNet.cat')))
    if ($LASTEXITCODE -ne 0) { Write-Output ("inf2cat_out=" + ($i2cOut -replace "\r?\n", ' | ')) }
    $sOut = & $signtool.FullName sign /fd sha256 /f $Pfx /p $PfxPassword (Join-Path $PkgDir 'HwidNet.cat') 2>&1 | Out-String
    Write-Output ("catsign_rc=" + $LASTEXITCODE)
    if ($LASTEXITCODE -ne 0) { Write-Output ("catsign_out=" + ($sOut -replace "\r?\n", ' | ')) }
    $out = & netcfg.exe -v -l (Join-Path $PkgDir 'HwidNet.inf') -c s -i $ComponentId 2>&1 | Out-String
    Write-Output ("netcfg_install_rc=" + $LASTEXITCODE)
    if ($LASTEXITCODE -ne 0) { Write-Output ("netcfg_out=" + ($out -replace "\r?\n", ' | ')) }
    New-Item -Path (Join-Path $svcKey 'Parameters') -Force | Out-Null
    Set-ItemProperty -Path (Join-Path $svcKey 'Parameters') -Name Seed -Value $Seed -Type String
    Write-Output ("seed_set=" + ((Get-ItemProperty -Path (Join-Path $svcKey 'Parameters') -Name Seed -ErrorAction SilentlyContinue).Seed -eq $Seed))
    Write-Output ("reboot_required=True")
    exit 0
}

if ($Action -eq 'uninstall') {
    $out = & netcfg.exe -v -u $ComponentId 2>&1 | Out-String
    Write-Output ("netcfg_uninstall_rc=" + $LASTEXITCODE)
    if ($LASTEXITCODE -ne 0) { Write-Output ("netcfg_out=" + ($out -replace "\r?\n", ' | ')) }
    Start-Sleep -Milliseconds 500
    & sc.exe delete $Service 2>&1 | Out-Null
    Write-Output ("sc_delete_rc=" + $LASTEXITCODE)
    Remove-Item -LiteralPath 'C:\Windows\System32\drivers\HwidNet.sys' -Force -ErrorAction SilentlyContinue
    Write-Output ("sys_present_after=" + (Test-Path 'C:\Windows\System32\drivers\HwidNet.sys'))
    Write-Output ("reboot_required=True")
    exit 0
}
