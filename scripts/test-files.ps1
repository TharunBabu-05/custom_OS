[CmdletBinding()]
param([string]$Image='build/rpi5-header/OurOS-Pi5-header-experimental-sd.img',
      [string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/file-tests | Out-Null
    $before=(Get-FileHash -LiteralPath $Image -Algorithm SHA256).Hash
    $sources=@('tests/kfile_host.c','filesystem/kfile.c','filesystem/page_cache.c','filesystem/vfs.c','filesystem/fuse.c','filesystem/ramfs.c',
        'filesystem/fat32.c','drivers/storage/partition.c','filesystem/persist.c','filesystem/data_extents.c','filesystem/ourfs_v7.c',
        'drivers/storage/block.c','lib/sha256.c','lib/compress.c','kernel/memory/heap.c')
    & $HostCompiler -DOUROS_PI5 -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Iinclude @sources -o build/file-tests/test-files.exe
    if ($LASTEXITCODE -ne 0) { throw 'Owned file handle test compilation failed' }
    & ./build/file-tests/test-files.exe $Image
    if ($LASTEXITCODE -ne 0) { throw 'Owned file handle tests failed' }
    $v7Image = Join-Path $ProjectRoot "build/file-tests/names-$([Guid]::NewGuid().ToString('N')).img"
    try {
        python scripts/mkfs-v7.py $Image $v7Image
        if ($LASTEXITCODE -ne 0) { throw 'V7 name cache fixture creation failed' }
        & ./build/file-tests/test-files.exe $v7Image
        if ($LASTEXITCODE -ne 0) { throw 'V7 name cache tests failed' }
    } finally {
        if (Test-Path -LiteralPath $v7Image) { Remove-Item -LiteralPath $v7Image }
    }
    $wideImage = Join-Path $ProjectRoot "build/file-tests/wide-$([Guid]::NewGuid().ToString('N')).img"
    try {
        python scripts/mkfs-v7.py $Image $wideImage --wide-files
        if ($LASTEXITCODE -ne 0) { throw 'V7 wide-file fixture creation failed' }
        & ./build/file-tests/test-files.exe $wideImage
        if ($LASTEXITCODE -ne 0) { throw 'V7 wide-file tests failed' }
    } finally {
        if (Test-Path -LiteralPath $wideImage) { Remove-Item -LiteralPath $wideImage }
    }
    if ((Get-FileHash -LiteralPath $Image -Algorithm SHA256).Hash -ne $before) { throw 'Source image changed' }
    Write-Output 'PASS: source image SHA256 unchanged; tests write only their in-memory copy.'
} finally { Pop-Location }
