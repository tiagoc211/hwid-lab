# sign-hwidecho.ps1 - sign the KMDF driver with a local self-signed test
# certificate and trust it on this machine only (disposable VM / test laptop).
# With testsigning on and Secure Boot off, Windows then loads the driver.
# Creates (once): Cert:\LocalMachine\My code-signing cert "CN=HWID Lab Test Signing",
# installs the public part in LocalMachine\Root and LocalMachine\TrustedPublisher,
# exports a PFX for repeated signing (stay on the local machine; never commit).
param(
    [string]$Sys = 'C:\ProgramData\hwidlab\driver\HwidEcho.sys',
    [string]$Subject = 'CN=HWID Lab Test Signing',
    [string]$Pfx = 'C:\ProgramData\hwidlab\driver\hwidlab-test.pfx',
    [string]$Cer = 'C:\ProgramData\hwidlab\driver\hwidlab-test.cer',
    [string]$PfxPassword = 'hwidlab-test-signing',
    [string]$KitsBin = 'C:\Program Files (x86)\Windows Kits\10\bin'
)
$ErrorActionPreference = 'Stop'
if (-not (Test-Path -LiteralPath $Sys)) { throw "driver missing: $Sys" }

# Locate signtool.exe (prefer x64, then arm64, then anything).
$signtool = $null
foreach ($arch in 'x64', 'arm64', 'x86') {
    $c = Get-ChildItem $KitsBin -Recurse -Filter signtool.exe -ErrorAction SilentlyContinue |
        Where-Object { $_.FullName -match ('\\' + $arch + '\\') } | Sort-Object FullName -Descending | Select-Object -First 1
    if ($c) { $signtool = $c.FullName; break }
}
if ($signtool) {
    Write-Output ("signtool_arch=" + (Split-Path (Split-Path $signtool -Parent) -Leaf))
} else {
    Write-Output "signtool_missing_scan=True"
}

# Find or create the test code-signing certificate in LocalMachine\My.
$cert = Get-ChildItem 'Cert:\LocalMachine\My' |
    Where-Object { $_.Subject -eq $Subject -and $_.HasPrivateKey } | Sort-Object NotAfter -Descending | Select-Object -First 1
if (-not $cert) {
    $cert = New-SelfSignedCertificate -Type CodeSigningCert -Subject $Subject `
        -CertStoreLocation 'Cert:\LocalMachine\My' -NotAfter (Get-Date).AddYears(3) `
        -KeyUsage DigitalSignature -Provider 'Microsoft Software Key Storage Provider'
    Write-Output "cert_created=True"
} else {
    Write-Output "cert_created=False"
}
Write-Output ("cert_thumbprint_len=" + $cert.Thumbprint.Length + " cert_notafter_utc=" + $cert.NotAfter.ToUniversalTime().ToString('yyyy-MM-dd'))

# Trust the public certificate on this machine. LocalMachine\Root can require
# interactive consent on Windows 11 and fail from a non-interactive session;
# try both stores and report, do not abort signing.
Export-Certificate -Cert $cert -FilePath $Cer -Force | Out-Null
$trust = @{}
foreach ($store in 'Root', 'TrustedPublisher') {
    $loc = 'Cert:\LocalMachine\' + $store
    try {
        $has = Get-ChildItem $loc | Where-Object { $_.Thumbprint -eq $cert.Thumbprint }
        if (-not $has) { Import-Certificate -FilePath $Cer -CertStoreLocation $loc -ErrorAction Stop | Out-Null }
        $trust[$store] = [bool](Get-ChildItem $loc | Where-Object { $_.Thumbprint -eq $cert.Thumbprint })
    } catch {
        $trust[$store] = $false
        $m = ($_.Exception.Message -replace '\s+', ' ')
        Write-Output ("trust_import_error_" + $store + "=" + $m.Substring(0, [Math]::Min(120, $m.Length)))
    }
}
Write-Output ("trusted_root=" + $trust['Root'])
Write-Output ("trusted_publisher=" + $trust['TrustedPublisher'])

# Export PFX once (for repeated signing without re-exporting prompts).
if (-not (Test-Path -LiteralPath $Pfx)) {
    $sec = ConvertTo-SecureString -String $PfxPassword -Force -AsPlainText
    Export-PfxCertificate -Cert $cert -FilePath $Pfx -Password $sec -Force | Out-Null
}

$signedOk = $false
if ($signtool) {
    & $signtool sign /fd sha256 /f $Pfx /p $PfxPassword /v $Sys 2>&1 | ForEach-Object { $_.ToString() } | Select-Object -Last 4
    Write-Output ("signtool_rc=" + $LASTEXITCODE)
    $signedOk = ($LASTEXITCODE -eq 0)
} else {
    Write-Output "signtool_missing=True"
    try {
        $ps = Set-AuthenticodeSignature -FilePath $Sys -Certificate $cert -HashAlgorithm SHA256 -ErrorAction Stop
        Write-Output ("ps_sign_status=" + [string]$ps.Status)
        $signedOk = ([string]$ps.Status -eq 'Valid')
    } catch {
        Write-Output ("ps_sign_error=" + ($_.Exception.Message -replace '\s+', ' '))
    }
}
$sig = Get-AuthenticodeSignature -FilePath $Sys
Write-Output ("sig_status=" + [string]$sig.Status)
Write-Output ("sig_subject_match=" + ($sig.SignerCertificate -and $sig.SignerCertificate.Subject -eq $Subject))
if (-not $signedOk -or [string]$sig.Status -ne 'Valid') { exit 1 }
exit 0
