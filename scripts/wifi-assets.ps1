# Pinned vendor radio assets only. Downloads/cache are ordinary project files.
. "$PSScriptRoot/windows-tools.ps1"
. "$PSScriptRoot/download.ps1"
$WifiAssets=Get-Content -Raw (Join-Path $ProjectRoot 'boot/wifi/assets.json') | ConvertFrom-Json
$WifiCache=Join-Path $ProjectRoot '.dist/wifi-firmware'
New-Item -ItemType Directory -Force $WifiCache | Out-Null
foreach ($asset in $WifiAssets.files) {
    $path=Join-Path $WifiCache $asset.name
    if (!(Test-Path -LiteralPath $path)) {
        if ($env:OUROS_OFFLINE -eq '1') { throw "Offline Wi-Fi dependency missing: $($asset.name)" }
        $url="https://raw.githubusercontent.com/RPi-Distro/firmware-nonfree/$($WifiAssets.revision)/$($asset.path)"
        Invoke-ResilientDownload $url $path $asset.sha256
    }
    if ((Get-Item -LiteralPath $path).Length -ne $asset.bytes -or (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash -ne $asset.sha256) { throw "Cached Wi-Fi asset pin mismatch: $($asset.name)" }
}
