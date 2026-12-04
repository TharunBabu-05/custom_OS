# Stable build metadata, shared by the kernel, app archive and Pi image tools.
function Get-OurOSBuildTime {
    if (!$env:SOURCE_DATE_EPOCH) {
        return [DateTimeOffset]::new(2026,11,8,0,0,0,[TimeSpan]::Zero)
    }
    [long]$seconds=0
    if ($env:SOURCE_DATE_EPOCH -cnotmatch '^\d+$' -or
        ![long]::TryParse($env:SOURCE_DATE_EPOCH,[ref]$seconds) -or $seconds -gt 253402300799) {
        throw 'SOURCE_DATE_EPOCH must be a nonnegative Unix timestamp in seconds.'
    }
    return [DateTimeOffset]::FromUnixTimeSeconds($seconds)
}

function Get-OurOSDosTime {
    $time=Get-OurOSBuildTime
    if ($time.Year -lt 1980) { return [DateTimeOffset]::new(1980,1,1,0,0,0,[TimeSpan]::Zero) }
    if ($time.Year -gt 2107) { return [DateTimeOffset]::new(2107,12,31,23,59,58,[TimeSpan]::Zero) }
    return $time
}

function Get-OurOSBuildFlags([string]$Root) {
    $forward=$Root.Replace('\','/')
    "-ffile-prefix-map=$Root=."
    if ($forward -cne $Root) { "-ffile-prefix-map=$forward=." }
    '-Wdate-time'
}

function Get-OurOSOrderedFiles([string]$Directory) {
    [string[]]$files=[IO.Directory]::GetFiles($Directory)
    [Array]::Sort($files,[StringComparer]::Ordinal)
    foreach ($file in $files) { Get-Item -LiteralPath $file }
}

function Write-OurOSZip([string]$Path,[object[]]$Files) {
    Add-Type -AssemblyName System.IO.Compression
    $time=Get-OurOSDosTime
    $stream=[IO.File]::Open($Path,[IO.FileMode]::Create,[IO.FileAccess]::Write)
    try {
        $zip=[IO.Compression.ZipArchive]::new($stream,[IO.Compression.ZipArchiveMode]::Create,$true)
        try {
            foreach ($file in $Files) {
                $entry=$zip.CreateEntry($file.Name,[IO.Compression.CompressionLevel]::Optimal)
                $entry.LastWriteTime=$time
                $inputFile=[IO.File]::OpenRead($file.FullName)
                try {
                    $outputFile=$entry.Open()
                    try { $inputFile.CopyTo($outputFile) }
                    finally { $outputFile.Dispose() }
                } finally { $inputFile.Dispose() }
            }
        } finally { $zip.Dispose() }
    } finally { $stream.Dispose() }
}
