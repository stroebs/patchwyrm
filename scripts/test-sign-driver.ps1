<#
.SYNOPSIS
  Signs a driver package with a throwaway certificate, for test machines only.
.DESCRIPTION
  Windows loads the result only with test signing enabled and the certificate
  trusted on that machine. See docs/windows.md. Never distribute a package
  signed this way.
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string]$Package,
    [string]$CertificateFile = "$Package\patchwyrm-test.cer"
)
$ErrorActionPreference = 'Stop'
$subject = 'CN=Patchwyrm Test Signing'
$cert = Get-ChildItem Cert:\CurrentUser\My -CodeSigningCert | Where-Object Subject -EQ $subject | Select-Object -First 1
if (-not $cert) {
    $cert = New-SelfSignedCertificate -Type CodeSigningCert -Subject $subject -CertStoreLocation Cert:\CurrentUser\My
}
$signtool = Get-ChildItem "${env:ProgramFiles(x86)}\Windows Kits\10\bin\*\x64\signtool.exe" |
    Sort-Object { [version]$_.Directory.Parent.Name } | Select-Object -Last 1
if (-not $signtool) { throw 'signtool.exe not found; install the Windows SDK.' }
# The catalog holds a hash of the .sys, so only the catalog needs a signature.
& $signtool.FullName sign /fd SHA256 /sha1 $cert.Thumbprint "$Package\patchwyrm.cat"
if ($LASTEXITCODE) { throw 'Signing failed.' }
Export-Certificate -Cert $cert -FilePath $CertificateFile | Out-Null
Write-Host "Signed. Certificate: $CertificateFile"
