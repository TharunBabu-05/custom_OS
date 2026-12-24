[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/ktest | Out-Null
    $sources=@('tests/ktest_host.c','kernel/ktest/runner.c','kernel/ktest/memory.c','kernel/ktest/scheduler.c',
        'kernel/ktest/vfs.c','kernel/memory/pages.c','kernel/memory/map.c','kernel/memory/heap.c','filesystem/ramfs.c',
        'kernel/scheduler/deadline_queue.c','kernel/scheduler/run_queue.c','kernel/scheduler/edf.c')
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -DOUROS_SELFTESTS -Iinclude @sources -o build/ktest/test-ktest.exe
    if ($LASTEXITCODE -ne 0) { throw 'In-kernel test runner host build failed' }
    & ./build/ktest/test-ktest.exe
    if ($LASTEXITCODE -ne 0) { throw 'In-kernel unit tests failed on the host' }
} finally { Pop-Location }
