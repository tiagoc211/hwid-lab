# Windows PowerShell 5.1 or later. No changes to the machine. Only JSON goes to stdout.
[CmdletBinding()]
param()
$ErrorActionPreference = 'Stop'

function Read-LabProbe {
    param([scriptblock]$Query)
    try {
        $value = & $Query
        if ($null -eq $value) { throw 'Empty result' }
        [ordered]@{ status = 'observed'; value = $value }
    } catch {
        [ordered]@{ status = 'unknown'; errorType = $_.Exception.GetType().Name }
    }
}

$report = [ordered]@{}
$report.schema = 1
$report.utc = [DateTime]::UtcNow.ToString('o')
$report.os = Read-LabProbe {
    $os = Get-CimInstance Win32_OperatingSystem
    $cv = Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion'
    $cpu = Get-CimInstance Win32_Processor | Select-Object -First 1
    $arch = switch ($cpu.Architecture) { 9 {'x64'} 12 {'ARM64'} default {'other'} }
    [ordered]@{ edition = $os.Caption; build = $os.BuildNumber; revision = $cv.UBR
        architecture = $arch; lastBootUTC = $os.LastBootUpTime.ToUniversalTime().ToString('o') }
}
$report.secureBoot = Read-LabProbe { Confirm-SecureBootUEFI }
$report.deviceGuard = Read-LabProbe {
    $dg = Get-CimInstance -Namespace 'root\Microsoft\Windows\DeviceGuard' -ClassName Win32_DeviceGuard
    if ($null -eq $dg.VirtualizationBasedSecurityStatus) { throw 'Missing status' }
    $running = $null
    if ($null -ne $dg.SecurityServicesRunning) { $running = $dg.SecurityServicesRunning -contains 2 }
    [ordered]@{ vbsStatus = $dg.VirtualizationBasedSecurityStatus; memoryIntegrityRunning = $running }
}
$report.tpm = Read-LabProbe {
    $tpm = Get-Tpm
    if ($null -eq $tpm.TpmPresent) { throw 'No response' }
    [ordered]@{ present = $tpm.TpmPresent; ready = $tpm.TpmReady }
}
$report.dumpMode = Read-LabProbe {
    (Get-ItemProperty 'HKLM:\SYSTEM\CurrentControlSet\Control\CrashControl' -Name CrashDumpEnabled).CrashDumpEnabled
}
$report.disks = Read-LabProbe {
    $items = @(Get-Disk)
    [ordered]@{ count = $items.Count; gptCount = @($items | Where-Object PartitionStyle -eq 'GPT').Count }
}
$report.adapters = Read-LabProbe { @(Get-NetAdapter).Count }
$report.memoryDevices = Read-LabProbe { @(Get-CimInstance Win32_PhysicalMemory).Count }
$report | ConvertTo-Json -Depth 5
