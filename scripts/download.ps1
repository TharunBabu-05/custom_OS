# Resilient downloads for setup and CI. A mirror or CDN hiccup (HTTP 503 from
# raw.githubusercontent.com, a busy QEMU mirror) must not fail a run: curl
# retries every error for up to five minutes, and the whole transfer is tried
# three times with a pause between. A pinned SHA-256 is checked before the file
# is moved into place; a mismatch is never retried.
function Invoke-ResilientDownload([string]$Url, [string]$Destination, [string]$Sha256) {
    $curl = Join-Path $env:SystemRoot 'System32/curl.exe'
    $part = "$Destination.part"
    for ($attempt = 1; $attempt -le 3; ++$attempt) {
        if (Test-Path -LiteralPath $part) { Remove-Item -LiteralPath $part -Force }
        & $curl --fail --location --silent --show-error --connect-timeout 20 --max-time 900 --retry 6 `
            --retry-all-errors --retry-delay 10 --retry-max-time 300 --output $part $Url
        if ($LASTEXITCODE -eq 0) {
            if ($Sha256 -and (Get-FileHash -LiteralPath $part -Algorithm SHA256).Hash -ne $Sha256) {
                Remove-Item -LiteralPath $part -Force
                throw "Download checksum mismatch: $Url"
            }
            Move-Item -LiteralPath $part -Destination $Destination -Force
            return
        }
        if ($attempt -lt 3) {
            Write-Warning "Download attempt $attempt failed (curl $LASTEXITCODE): $Url; retrying in 30 s"
            Start-Sleep -Seconds 30
        }
    }
    throw "Download failed: $Url"
}
