# mac-spoof.ps1 - Phase 4 user-mode NIC MAC layer.
#
# Derives a deterministic locally administered MAC per adapter from the
# adapter's original MAC and a seed, and applies it through the vendor
# NetworkAddress keyword on the adapter's class key:
#
#   token = 02 : SHA-256("hwidlab/net/v1/" + seed + ":" + orig_mac_12hex_lower)[0:5]
#   NetworkAddress = token (12 hex, uppercase)
#
# Drivers that hide the "Network Address" advanced property (e.g. Intel Wi-Fi)
# ignore the keyword until the Ndi\Params\NetworkAddress definition exists, so
# apply creates that parameter subkey the first time it is missing.
#
# Every change is journaled in C:\ProgramData\hwidlab\mac-journal.json (per
# adapter InterfaceGuid: original MAC, derived MAC, whether we created the
# Ndi\Params\NetworkAddress subkey). The original MAC never leaves the machine;
# console output prints only booleans and derived tokens.
#
# Actions:
#   apply  - derive + set NetworkAddress for each -Adapter, journal, restart it
#            (idempotent; re-derives from the journal's original MAC, never from
#            an already-spoofed MAC)
#   revert - delete NetworkAddress (and the parameter subkey we created), drop
#            the journal entry, restart the adapter
#   status - tokens only: key found, value/subkey presence, matches journal
#
# Note: restarting the Wi-Fi adapter drops a T3/remote session carried over
# Wi-Fi for a few seconds. Run apply/revert for Wi-Fi from a detached process
# (Start-Process powershell ... -RedirectStandardOutput log) and read the log
# after the session reconnects.
[CmdletBinding()]
param(
    [ValidateSet('apply', 'revert', 'status')]
    [string]$Action = 'status',
    [string]$Seed = 'phase4-net-laptop',
    [string[]]$Adapter = @('Wi-Fi 2', 'Ethernet 2'),
    [switch]$NoRestart,
    [string]$Journal = 'C:\ProgramData\hwidlab\mac-journal.json'
)

$ErrorActionPreference = 'Stop'
$ClassBase = 'HKLM:\SYSTEM\CurrentControlSet\Control\Class\{4D36E972-E325-11CE-BFC1-08002BE10318}'

function Out([string]$s) { Write-Output $s }

function Get-Journal {
    if (Test-Path -LiteralPath $Journal) {
        try {
            $raw = Get-Content -LiteralPath $Journal -Raw
            if ($raw -and $raw.Trim().Length -gt 0) { return @($raw | ConvertFrom-Json) }
        } catch { }
    }
    return @()
}

function Save-Journal($entries) {
    $dir = Split-Path -Parent $Journal
    if (-not (Test-Path -LiteralPath $dir)) { New-Item -ItemType Directory -Force -Path $dir | Out-Null }
    $json = ConvertTo-Json -InputObject @($entries) -Depth 5
    Set-Content -LiteralPath $Journal -Value $json -Encoding UTF8
}

function Find-ClassKey($a) {
    $g = '{' + ($a.InterfaceGuid.Trim('{}')) + '}'
    foreach ($k in Get-ChildItem $ClassBase -ErrorAction SilentlyContinue) {
        $p = Get-ItemProperty -LiteralPath $k.PSPath -ErrorAction SilentlyContinue
        if ($p.NetCfgInstanceId -eq $g) {
            return [pscustomobject]@{ Path = $k.PSPath; SubKey = $k.PSChildName; Props = $p }
        }
    }
    return $null
}

function Get-DerivedMac([string]$seed, [string]$orig12) {
    $sha = [System.Security.Cryptography.SHA256]::Create()
    try {
        $bytes = [Text.Encoding]::ASCII.GetBytes("hwidlab/net/v1/$seed`:$orig12")
        $h = $sha.ComputeHash($bytes)
        $tok = ($h[0..4] | ForEach-Object { $_.ToString('x2') }) -join ''
        return ('02' + $tok)
    } finally { $sha.Dispose() }
}

function Get-Mac12($a) { return (($a.MacAddress -replace '[^0-9A-Fa-f]', '').ToLower()) }

# Create the Ndi\Params\NetworkAddress keyword definition when missing.
# Returns $true when this call created the subkey.
function Ensure-ParamKey([string]$classPath, [string]$orig12) {
    $p = Join-Path $classPath 'Ndi\Params\NetworkAddress'
    if (Test-Path -LiteralPath $p) { return $false }
    New-Item -Path $p -Force | Out-Null
    New-ItemProperty -LiteralPath $p -Name 'ParamDesc' -Value 'Network Address' -PropertyType String -Force | Out-Null
    New-ItemProperty -LiteralPath $p -Name 'default' -Value $orig12.ToUpper() -PropertyType String -Force | Out-Null
    New-ItemProperty -LiteralPath $p -Name 'LimitText' -Value '12' -PropertyType String -Force | Out-Null
    New-ItemProperty -LiteralPath $p -Name 'Optional' -Value '1' -PropertyType String -Force | Out-Null
    New-ItemProperty -LiteralPath $p -Name 'type' -Value 'edit' -PropertyType String -Force | Out-Null
    New-ItemProperty -LiteralPath $p -Name 'UpperCase' -Value '1' -PropertyType String -Force | Out-Null
    return $true
}

function Restart-Adapter([string]$name) {
    try {
        Restart-NetAdapter -Name $name -Confirm:$false -ErrorAction Stop
        return $true
    } catch {
        return $false
    }
}

# Accept both -Adapter 'Wi-Fi 2','Ethernet 2' and a single comma-joined list
# (powershell.exe -File passes string arrays as one comma-joined token).
$adapterNames = @()
foreach ($x in $Adapter) { $adapterNames += @(($x -split ',') | ForEach-Object { $_.Trim() } | Where-Object { $_ }) }

$entries = @(Get-Journal)

if ($Action -eq 'status') {
    Out ("journal_entries=" + $entries.Count)
    foreach ($name in $adapterNames) {
        $a = Get-NetAdapter -Name $name -ErrorAction SilentlyContinue
        if (-not $a) { Out ("adapter=$name present=False"); continue }
        $ck = Find-ClassKey $a
        $cur = Get-Mac12 $a
        $j = $entries | Where-Object { $_.guid -eq $a.InterfaceGuid } | Select-Object -First 1
        $hasVal = [bool]($ck -and ($null -ne $ck.Props.NetworkAddress))
        $paramKey = [bool]($ck -and (Test-Path -LiteralPath (Join-Path $ck.Path 'Ndi\Params\NetworkAddress')))
        $locally = ($cur.Length -eq 12 -and $cur.Substring(1, 1) -match '[26ae]')
        Out ("adapter=$name status=" + $a.Status + " class_key=" + $(if ($ck) { $ck.SubKey } else { 'none' }) +
             " has_network_address_value=" + $hasVal + " param_key_present=" + $paramKey +
             " current_is_locally_administered=" + $locally + " journaled=" + [bool]$j +
             " current_equals_journal_spoof=" + [bool]($j -and ($j.spoof -eq $cur)))
    }
    exit 0
}

if ($Action -eq 'apply') {
    foreach ($name in $adapterNames) {
        $a = Get-NetAdapter -Name $name -ErrorAction SilentlyContinue
        if (-not $a) { Out ("adapter=$name present=False"); continue }
        $ck = Find-ClassKey $a
        if (-not $ck) { Out ("adapter=$name class_key_found=False"); continue }
        $cur = Get-Mac12 $a
        $j = $entries | Where-Object { $_.guid -eq $a.InterfaceGuid } | Select-Object -First 1
        if ($j) {
            $orig = [string]$j.original
            $createdParam = [bool]$j.createdParamKey
            $hadValue = [bool]$j.hadValue
        } else {
            $orig = $cur
            $createdParam = $false
            $hadValue = ($null -ne $ck.Props.NetworkAddress)
        }
        $spoof = Get-DerivedMac $Seed $orig
        $madeParam = Ensure-ParamKey $ck.Path $orig
        if ($madeParam) { $createdParam = $true }
        New-ItemProperty -LiteralPath $ck.Path -Name 'NetworkAddress' -Value $spoof.ToUpper() -PropertyType String -Force | Out-Null

        $rec = [pscustomobject]@{
            guid            = $a.InterfaceGuid
            name            = $name
            classKey        = $ck.SubKey
            original        = $orig
            spoof           = $spoof
            seed            = $Seed
            createdParamKey = $createdParam
            hadValue        = $hadValue
        }
        $entries = @($entries | Where-Object { $_.guid -ne $a.InterfaceGuid }) + @($rec)
        Save-Journal $entries

        $restarted = $false
        if (-not $NoRestart) { $restarted = Restart-Adapter $name }
        if ($restarted) { Start-Sleep -Seconds 3 }
        $a2 = Get-NetAdapter -Name $name -ErrorAction SilentlyContinue
        $after = if ($a2) { Get-Mac12 $a2 } else { '' }
        Out ("adapter=$name spoof=$spoof registry_set=True param_key_created=$madeParam restarted=$restarted " +
             "mac_equals_spoof=" + ($after -eq $spoof) + " status=" + $(if ($a2) { $a2.Status } else { 'missing' }) +
             " ipv4_count=" + $(if ($a2) { @(Get-NetIPAddress -InterfaceIndex $a2.ifIndex -AddressFamily IPv4 -ErrorAction SilentlyContinue).Count } else { 0 }))
    }
    exit 0
}

if ($Action -eq 'revert') {
    $names = @($adapterNames)
    foreach ($e in $entries) { if ($names -notcontains $e.name) { $names += $e.name } }
    foreach ($name in $names) {
        $a = Get-NetAdapter -Name $name -ErrorAction SilentlyContinue
        if (-not $a) { Out ("adapter=$name present=False"); continue }
        $ck = Find-ClassKey $a
        if (-not $ck) { Out ("adapter=$name class_key_found=False"); continue }
        $j = $entries | Where-Object { $_.guid -eq $a.InterfaceGuid } | Select-Object -First 1
        $removedValue = $false
        if ($null -ne $ck.Props.NetworkAddress) {
            Remove-ItemProperty -LiteralPath $ck.Path -Name 'NetworkAddress' -ErrorAction SilentlyContinue
            $removedValue = $true
        }
        $removedParam = $false
        if ($j -and $j.createdParamKey -eq $true) {
            $p = Join-Path $ck.Path 'Ndi\Params\NetworkAddress'
            if (Test-Path -LiteralPath $p) {
                Remove-Item -LiteralPath $p -Recurse -Force -ErrorAction SilentlyContinue
                $removedParam = $true
            }
        }
        if ($j) { $entries = @($entries | Where-Object { $_.guid -ne $a.InterfaceGuid }); Save-Journal $entries }
        $restarted = $false
        if (-not $NoRestart) { $restarted = Restart-Adapter $name }
        if ($restarted) { Start-Sleep -Seconds 3 }
        $a2 = Get-NetAdapter -Name $name -ErrorAction SilentlyContinue
        $after = if ($a2) { Get-Mac12 $a2 } else { '' }
        Out ("adapter=$name removed_value=$removedValue removed_param_key=$removedParam restarted=$restarted " +
             "mac_is_globally_unique=" + ($after.Length -eq 12 -and $after.Substring(1, 1) -notmatch '[26ae]') +
             " status=" + $(if ($a2) { $a2.Status } else { 'missing' }))
    }
    exit 0
}
