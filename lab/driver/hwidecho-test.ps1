# hwidecho-test.ps1 - load/unload + IOCTL test for the minimal KMDF driver
# lab/driver/HwidEcho.c in the work guest (or the HP OMEN laptop, x64 build).
# Prints only short tokens/booleans (no raw machine identifiers).
param(
    [ValidateSet('smoke', 'status', 'start', 'stop', 'delete', 'cycles')]
    [string]$Action = 'smoke',
    [int]$Cycles = 5,
    [string]$Service = 'HwidEcho',
    [string]$Built = 'C:\ProgramData\hwidlab\driver\HwidEcho.sys',
    [string]$Sys = 'C:\Windows\System32\drivers\HwidEcho.sys'
)
$ErrorActionPreference = 'Continue'
$progress = 'SilentlyContinue'

Add-Type -TypeDefinition @"
using System;
using System.Runtime.InteropServices;
public static class HwidEchoNative {
    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    public static extern IntPtr CreateFileW(string lpFileName, uint dwDesiredAccess, uint dwShareMode,
        IntPtr lpSecurityAttributes, uint dwCreationDisposition, uint dwFlagsAndAttributes, IntPtr hTemplateFile);
    [DllImport("kernel32.dll", SetLastError = true)]
    public static extern bool DeviceIoControl(IntPtr hDevice, uint dwIoControlCode,
        byte[] lpInBuffer, uint nInBufferSize, byte[] lpOutBuffer, uint nOutBufferSize,
        out uint lpBytesReturned, IntPtr lpOverlapped);
    [DllImport("kernel32.dll", SetLastError = true)]
    public static extern bool CloseHandle(IntPtr hObject);
}
"@

$CTL_PING = [uint32]0x00222000
$CTL_ECHO = [uint32]0x00222004
$INVALID_HANDLE = [IntPtr](-1)
$GENERIC_RW = [uint32]3221225472   # 0xC0000000 (GENERIC_READ | GENERIC_WRITE)
$OPEN_EXISTING = [uint32]3

function Open-Echo {
    $h = [HwidEchoNative]::CreateFileW('\\.\HwidEcho', $GENERIC_RW, 0, [IntPtr]::Zero, $OPEN_EXISTING, 0, [IntPtr]::Zero)
    if ($h -eq $INVALID_HANDLE) {
        return @{ handle = $h; ok = $false; err = [Runtime.InteropServices.Marshal]::GetLastWin32Error() }
    }
    return @{ handle = $h; ok = $true; err = 0 }
}
function Close-Echo([IntPtr]$h) { if ($h -ne $INVALID_HANDLE) { [void][HwidEchoNative]::CloseHandle($h) } }

function Invoke-Ping {
    $op = Open-Echo
    if (-not $op.ok) { return @{ ok = $false; open_err = $op.err } }
    try {
        $out = New-Object byte[] 16
        $ret = [uint32]0
        $ok = [HwidEchoNative]::DeviceIoControl($op.handle, $CTL_PING, $null, 0, $out, 16, [ref]$ret, [IntPtr]::Zero)
        $err = [Runtime.InteropServices.Marshal]::GetLastWin32Error()
        if (-not $ok) { return @{ ok = $false; io_err = $err } }
        $abi = [BitConverter]::ToUInt32($out, 0)
        $ver = [BitConverter]::ToUInt32($out, 4)
        $magic = [BitConverter]::ToUInt32($out, 8)
        $count = [BitConverter]::ToUInt32($out, 12)
        return @{ ok = ($ret -eq 16 -and $abi -eq 1 -and $ver -eq 0x00010000 -and $magic -eq 0x4F444957); ret = [int]$ret; abi = $abi; ver = $ver; magic = $magic; count = $count; err = 0 }
    } finally { Close-Echo $op.handle }
}

function Invoke-Echo([byte[]]$data) {
    $op = Open-Echo
    if (-not $op.ok) { return @{ ok = $false; open_err = $op.err } }
    try {
        $out = New-Object byte[] $data.Length
        $ret = [uint32]0
        $ok = [HwidEchoNative]::DeviceIoControl($op.handle, $CTL_ECHO, $data, [uint32]$data.Length, $out, [uint32]$out.Length, [ref]$ret, [IntPtr]::Zero)
        $err = [Runtime.InteropServices.Marshal]::GetLastWin32Error()
        if (-not $ok) { return @{ ok = $false; io_err = $err } }
        $same = ($ret -eq $data.Length)
        for ($i = 0; $i -lt $data.Length -and $same; $i++) { if ($out[$i] -ne $data[$i]) { $same = $false } }
        return @{ ok = $same; ret = [int]$ret; err = 0 }
    } finally { Close-Echo $op.handle }
}

function Get-SvcState {
    $svc = Get-Service -Name $Service -ErrorAction SilentlyContinue
    if (-not $svc) { return 'Absent' }
    return [string]$svc.Status
}
function Run-Sc([string[]]$a) {
    $out = & sc.exe @a 2>&1 | Out-String
    return @{ rc = $LASTEXITCODE; out = $out }
}

function Install-Driver {
    $srcOk = Test-Path -LiteralPath $Built
    if (-not $srcOk) { return @{ ok = $false; err = 'built_missing' } }
    Copy-Item -LiteralPath $Built -Destination $Sys -Force
    $r = Run-Sc @('create', $Service, 'type=', 'kernel', 'start=', 'demand', 'binPath=', $Sys, 'DisplayName=', 'HWID Lab Echo (KMDF)')
    return @{ ok = ($r.rc -eq 0); rc = $r.rc; out = $r.out }
}

function Start-Driver {
    $r = Run-Sc @('start', $Service)
    return @{ rc = $r.rc; state = (Get-SvcState); out = $r.out }
}
function Stop-Driver {
    $r = Run-Sc @('stop', $Service)
    return @{ rc = $r.rc; state = (Get-SvcState); out = $r.out }
}

if ($Action -eq 'status') {
    Write-Output ("service_state=" + (Get-SvcState))
    Write-Output ("sys_exists=" + (Test-Path -LiteralPath $Sys))
    $p = Invoke-Ping
    Write-Output ("ping_ok=" + [bool]$p.ok + " open_err=" + $p.open_err + " io_err=" + $p.io_err)
    exit 0
}

if ($Action -eq 'start') { $r = Start-Driver; Write-Output ("start_rc=" + $r.rc + " state=" + $r.state); exit ([int]($r.rc -ne 0)) }
if ($Action -eq 'stop') { $r = Stop-Driver; Write-Output ("stop_rc=" + $r.rc + " state=" + $r.state); exit ([int]($r.rc -ne 0)) }
if ($Action -eq 'delete') {
    if ((Get-SvcState) -eq 'Running') { $null = Stop-Driver; Start-Sleep -Seconds 1 }
    $r = Run-Sc @('delete', $Service)
    Write-Output ("delete_rc=" + $r.rc + " state=" + (Get-SvcState))
    exit ([int]($r.rc -ne 0))
}

if ($Action -eq 'smoke' -or $Action -eq 'cycles') {
    $isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
    Write-Output ("isAdmin=" + $isAdmin)
    if (-not $isAdmin) { exit 1 }
    if ((Get-SvcState) -eq 'Absent') {
        $ins = Install-Driver
        Write-Output ("install_rc=" + $ins.rc + " install_ok=" + [bool]$ins.ok)
        if (-not $ins.ok) { Write-Output $ins.out; exit 1 }
    } else {
        $s = Stop-Driver; Start-Sleep -Seconds 1
        $null = Run-Sc @('delete', $Service); Start-Sleep -Seconds 1
        $ins = Install-Driver
        Write-Output ("reinstall_rc=" + $ins.rc + " install_ok=" + [bool]$ins.ok)
        if (-not $ins.ok) { Write-Output $ins.out; exit 1 }
    }
    $st = Start-Driver
    Write-Output ("start_rc=" + $st.rc + " start_state=" + $st.state)
    if ($st.rc -ne 0 -or $st.state -ne 'Running') { Write-Output ("start_out=" + ($st.out -replace "\r?\n", ' | ')); exit 1 }
    Start-Sleep -Milliseconds 500
    $p = Invoke-Ping
    Write-Output ("ping_ok=" + [bool]$p.ok + " ping_ret=" + $p.ret + " abi=" + $p.abi + " magic_present=" + ($p.magic -eq 0x4F444957) + " count=" + $p.count)
    $msg = [Text.Encoding]::ASCII.GetBytes('hwid-echo-1234')
    $e = Invoke-Echo $msg
    Write-Output ("echo_ok=" + [bool]$e.ok + " echo_ret=" + $e.ret)

    if ($Action -eq 'cycles') {
        $pass = 0; $fail = 0
        for ($i = 1; $i -le $Cycles; $i++) {
            $sp = Stop-Driver
            Start-Sleep -Milliseconds 400
            $sping_stopped = Invoke-Ping
            $sst = Start-Driver
            Start-Sleep -Milliseconds 400
            $sping_running = Invoke-Ping
            $okc = ($sp.rc -eq 0) -and ($sst.rc -eq 0) -and ($sst.state -eq 'Running') -and (-not $sping_stopped.ok) -and ($sping_running.ok)
            if ($okc) { $pass++ } else { $fail++; Write-Output ("cycle_{0}=fail stop_rc={1} restarted={2} stopped_ping={3} running_ping={4}" -f $i, $sp.rc, $sst.rc, $sping_stopped.ok, $sping_running.ok) }
        }
        Write-Output ("cycles_pass=" + $pass + " cycles_fail=" + $fail)
    }

    $sto = Stop-Driver
    Write-Output ("stop_rc=" + $sto.rc + " stop_state=" + $sto.state)
    Start-Sleep -Milliseconds 400
    $after = Invoke-Ping
    Write-Output ("open_after_stop_failed=" + (-not $after.ok) + " open_err=" + $after.open_err)
    $del = Run-Sc @('delete', $Service)
    Write-Output ("delete_rc=" + $del.rc + " state_after_delete=" + (Get-SvcState))
    if ($Action -eq 'smoke') {
        $okAll = ($st.rc -eq 0) -and $p.ok -and $e.ok -and ($sto.rc -eq 0) -and (-not $after.ok) -and ($del.rc -eq 0)
        Write-Output ("SMOKE_OK=" + $okAll)
        if (-not $okAll) { exit 1 }
    }
}
exit 0
