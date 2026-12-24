[CmdletBinding()]
param([string]$Image='build/rpi5-header/OurOS-Pi5-header-experimental-sd.img',
      [string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/storage-tests | Out-Null
    $sources=@('tests/storage_host.c','drivers/storage/block.c','drivers/storage/sdhci.c','drivers/storage/pi5_sd_probe.c','kernel/core/dt_resources.c',
        'filesystem/fat32.c','drivers/storage/partition.c','filesystem/persist.c','filesystem/data_extents.c','filesystem/ourfs_v7.c','lib/sha256.c','lib/compress.c',
        'filesystem/ramfs.c','kernel/memory/heap.c','filesystem/vfs.c','filesystem/fuse.c','filesystem/kfile.c','filesystem/page_cache.c','kernel/core/dt_property.c')
    & $HostCompiler -DOUROS_PI5 -std=c11 -O2 -Wall -Wextra -Werror -Iinclude @sources -o build/storage-tests/test-storage.exe
    if ($LASTEXITCODE -ne 0) { throw 'Storage host test compilation failed' }
    & ./build/storage-tests/test-storage.exe $Image
    if ($LASTEXITCODE -ne 0) { throw 'Storage host tests failed' }
    & "$PSScriptRoot/test-persist.ps1" -HostCompiler $HostCompiler
} finally { Pop-Location }
