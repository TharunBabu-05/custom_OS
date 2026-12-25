[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/storage-tests | Out-Null
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Iinclude tests/block_queue_host.c drivers/storage/block_queue.c drivers/storage/block.c -o build/storage-tests/test-block-queue.exe
    if ($LASTEXITCODE -ne 0) { throw 'Block queue host compilation failed' }
    & ./build/storage-tests/test-block-queue.exe
    if ($LASTEXITCODE -ne 0) { throw 'Block queue host tests failed' }
} finally { Pop-Location }
