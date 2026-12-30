[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    $exe='build/journal-tests/ourfs-v7.exe'
    New-Item -ItemType Directory -Force (Split-Path $exe -Parent) | Out-Null
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Iinclude tests/ourfs_v7_host.c filesystem/ourfs_v7.c drivers/storage/block.c lib/sha256.c lib/compress.c -o $exe
    if ($LASTEXITCODE) { throw 'OurFS v7 journal test compilation failed' }
    & (Resolve-Path -LiteralPath $exe).Path
    if ($LASTEXITCODE) { throw 'OurFS v7 journal tests failed' }
    $scale='build/journal-tests/ourfs-v7-scale.exe'
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Iinclude tests/ourfs_v7_scale_host.c filesystem/ourfs_v7.c drivers/storage/block.c lib/sha256.c lib/compress.c -o $scale
    if ($LASTEXITCODE) { throw 'OurFS v7 scale test compilation failed' }
    & (Resolve-Path -LiteralPath $scale).Path
    if ($LASTEXITCODE) { throw 'OurFS v7 scale tests failed' }
    $crash='build/journal-tests/ourfs-v7-crash.exe'
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Iinclude tests/ourfs_v7_crash_host.c filesystem/ourfs_v7.c drivers/storage/block.c drivers/storage/block_queue.c lib/sha256.c lib/compress.c -o $crash
    if ($LASTEXITCODE) { throw 'OurFS v7 crash-consistency test compilation failed' }
    & (Resolve-Path -LiteralPath $crash).Path
    if ($LASTEXITCODE) { throw 'OurFS v7 crash-consistency tests failed' }
    & (Resolve-Path -LiteralPath $crash).Path --queued
    if ($LASTEXITCODE) { throw 'OurFS v7 queued crash-consistency tests failed' }
} finally { Pop-Location }
