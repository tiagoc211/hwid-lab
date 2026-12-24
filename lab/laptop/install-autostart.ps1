# install-autostart.ps1 - register an elevated logon task for T3 Code on the test laptop.
#
# Run elevated. After a reboot, logging in as the user starts T3 Code with an
# elevated token (no UAC prompt), so the linked environment comes back for the
# next test step. The login itself still needs the user (no auto-logon is set).
#
# The task runs only at logon; it does not start a second instance while T3 is
# already running. Verify with: Get-ScheduledTask -TaskName HwidLab-T3Code
[CmdletBinding()]
param(
    [string]$TaskName = 'HwidLab-T3Code',
    [string]$T3Exe = "$env:LOCALAPPDATA\Programs\t3code\T3 Code (Beta).exe",
    [string]$User = "$env:USERDOMAIN\$env:USERNAME"
)
$ErrorActionPreference = 'Stop'
if (-not (Test-Path $T3Exe)) { throw "T3 Code executable not found: $T3Exe" }

$action = New-ScheduledTaskAction -Execute $T3Exe -WorkingDirectory (Split-Path -Parent $T3Exe)
$trigger = New-ScheduledTaskTrigger -AtLogOn -User $User
$principal = New-ScheduledTaskPrincipal -UserId $User -LogonType Interactive -RunLevel Highest
$settings = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries `
    -StartWhenAvailable -ExecutionTimeLimit ([TimeSpan]::Zero) -MultipleInstances IgnoreNew

Register-ScheduledTask -TaskName $TaskName -Action $action -Trigger $trigger -Principal $principal -Settings $settings -Force | Out-Null
$t = Get-ScheduledTask -TaskName $TaskName
$info = [ordered]@{
    taskName  = $t.TaskName
    state     = [string]$t.State
    userId    = $t.Principal.UserId
    runLevel  = [string]$t.Principal.RunLevel
    logonType = [string]$t.Principal.LogonType
    execute   = $t.Actions[0].Execute
    triggers  = @($t.Triggers | ForEach-Object { $_.CimClass.CimClassName })
}
$info | ConvertTo-Json -Depth 5
