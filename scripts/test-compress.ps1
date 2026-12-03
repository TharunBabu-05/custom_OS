[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    $root=(New-Item -ItemType Directory -Force build/compress-tests).FullName
    $raw=Join-Path $root 'reference.log'
    $in=Join-Path $root 'reference.gz'
    $out=Join-Path $root 'ouros.gz'
    $exe=Join-Path $root 'compress-host.exe'
    $lines=foreach ($i in 1..1300) { "event $i status=$($i%5) port=$($i%37) request processed by OurOS"+[char]10 }
    $sample=[Text.Encoding]::ASCII.GetBytes($lines -join '')
    [IO.File]::WriteAllBytes($raw,$sample)
    $file=[IO.File]::Create($in)
    try {
        $gzip=[IO.Compression.GZipStream]::new($file,[IO.Compression.CompressionLevel]::Optimal)
        try { $gzip.Write($sample,0,$sample.Length) } finally { $gzip.Dispose() }
    } finally { $file.Dispose() }
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Iinclude tests/compress_host.c lib/compress.c -o $exe
    if ($LASTEXITCODE) { throw 'Compression test compilation failed' }
    & $exe $raw $in $out
    if ($LASTEXITCODE) { throw 'Compression tests failed' }
    $file=[IO.File]::OpenRead($out)
    $plain=[IO.MemoryStream]::new()
    try {
        $gzip=[IO.Compression.GZipStream]::new($file,[IO.Compression.CompressionMode]::Decompress)
        try { $gzip.CopyTo($plain) } finally { $gzip.Dispose() }
        if ([Convert]::ToBase64String($plain.ToArray()) -cne [Convert]::ToBase64String($sample)) {
            throw 'Host gzip decoder output differs'
        }
    } finally { $file.Dispose();$plain.Dispose() }
    Write-Output 'PASS: independent Windows gzip encoding and decoding match the in-tree codec.'
} finally { Pop-Location }
