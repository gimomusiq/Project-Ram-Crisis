param(
    [string]$CertificatePath,
    [SecureString]$CertificatePassword = $null,
    [string]$TimestampUrl = "http://timestamp.digicert.com",
    [string]$OutputFolder = "$(Split-Path -Path $MyInvocation.MyCommand.Definition -Parent)\package"
)

if ([string]::IsNullOrWhiteSpace($CertificatePath)) {
    Write-Error "CertificatePath is required: pass the path to the code-signing certificate file (.pfx)."
    exit 1
}
if (-not (Test-Path -LiteralPath $CertificatePath -PathType Leaf)) {
    Write-Error "Certificate file not found (expected an existing file): $CertificatePath"
    exit 1
}

$timestampUri = $null
if (-not [Uri]::TryCreate($TimestampUrl, [UriKind]::Absolute, [ref]$timestampUri) -or
    $timestampUri.Scheme -notin @("http", "https")) {
    Write-Error "TimestampUrl must be a valid http(s) URL: $TimestampUrl"
    exit 1
}
if ([string]::IsNullOrWhiteSpace($OutputFolder)) {
    Write-Error "OutputFolder must be a non-empty folder path."
    exit 1
}

$scriptDir = Split-Path -Path $MyInvocation.MyCommand.Definition -Parent
$driverPath = Join-Path $scriptDir "ram_dedupe.sys"

if (-not (Test-Path $driverPath)) {
    Write-Error "Driver binary not found: $driverPath"
    exit 1
}

if (-not $CertificatePassword) {
    Write-Host "Certificate password not supplied. Prompting securely."
    $CertificatePassword = Read-Host -AsSecureString "Enter certificate password"
}

# The password is passed through as a SecureString only; it is never
# converted to plaintext or written to the log in this script.
Write-Host "Signing driver using certificate: $CertificatePath"
& "$scriptDir\sign_driver.ps1" -DriverPath $driverPath -CertificatePath $CertificatePath -CertificatePassword $CertificatePassword -TimestampUrl $TimestampUrl
$signExitCode = $LASTEXITCODE
$CertificatePassword = $null
if ($signExitCode -ne 0) {
    Write-Error "Driver signing failed"
    exit $signExitCode
}

Write-Host "Packaging signed driver into ZIP archive"
& "$scriptDir\package_driver.ps1" -OutputFolder $OutputFolder
if ($LASTEXITCODE -ne 0) {
    Write-Error "Driver packaging failed"
    exit $LASTEXITCODE
}

$zipFiles = Get-ChildItem -Path $scriptDir -Filter "ram_dedupe_package_*.zip" | Sort-Object LastWriteTime -Descending
if ($zipFiles.Count -eq 0) {
    Write-Error "No package archive found after packaging"
    exit 1
}

Write-Host "Signed driver package created successfully: $($zipFiles[0].FullName)"
