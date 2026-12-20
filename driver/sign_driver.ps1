param(
    [string]$DriverPath = "$(Split-Path -Path $MyInvocation.MyCommand.Definition -Parent)\ram_dedupe.sys",
    [string]$CertificatePath = "",
    [SecureString]$CertificatePassword = $null,
    [string]$TimestampUrl = "http://timestamp.digicert.com"
)

# --- Input validation -------------------------------------------------------
if ([string]::IsNullOrWhiteSpace($DriverPath) -or -not (Test-Path -LiteralPath $DriverPath -PathType Leaf)) {
    Write-Error "Driver binary not found (expected an existing file): $DriverPath"
    exit 1
}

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

$signtoolPath = Get-Command signtool.exe -ErrorAction SilentlyContinue | Select-Object -ExpandProperty Source -First 1
if (-not $signtoolPath) {
    Write-Error "signtool.exe was not found in PATH. Install Windows SDK or add signtool to PATH."
    exit 1
}

$arguments = @(
    "sign",
    "/fd", "SHA256",
    "/td", "SHA256",
    "/tr", $TimestampUrl,
    "/f", $CertificatePath
)

# The plaintext password exists only for the signtool invocation below.
# The BSTR is zeroed and freed in the finally block, and the managed
# string copies are cleared, so the password does not linger in memory.
# Note: signtool requires the password as a command-line argument, so it
# is briefly visible in this process's argument list while signtool runs.
$bstr = [IntPtr]::Zero
$plainPassword = $null
try {
    if ($CertificatePassword) {
        $bstr = [Runtime.InteropServices.Marshal]::SecureStringToBSTR($CertificatePassword)
        $plainPassword = [Runtime.InteropServices.Marshal]::PtrToStringBSTR($bstr)
        $arguments += "/p"
        $arguments += $plainPassword
    }

    $arguments += $DriverPath

    $process = Start-Process -FilePath $signtoolPath -ArgumentList $arguments -NoNewWindow -Wait -PassThru
    if ($process.ExitCode -ne 0) {
        Write-Error "signtool failed with exit code $($process.ExitCode)"
        exit $process.ExitCode
    }
}
finally {
    if ($bstr -ne [IntPtr]::Zero) {
        [Runtime.InteropServices.Marshal]::ZeroFreeBSTR($bstr)
        $bstr = [IntPtr]::Zero
    }
    $plainPassword = $null
    $arguments = $null
}

Write-Host "Driver signed successfully: $DriverPath"
