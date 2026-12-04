[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    $out=(New-Item -ItemType Directory -Force build/concurrency-tests).FullName
    $exe=Join-Path $out 'model-replay.exe'
    $sources=@('tests/concurrency_model_host.c','kernel/scheduler/run_queue.c','kernel/scheduler/futex_queue.c',
               'kernel/memory/pages.c','kernel/memory/map.c','lib/probe_vm.c')
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Iinclude @sources -o $exe
    if ($LASTEXITCODE) { throw 'Concurrency replay compilation failed' }
    & $exe
    if ($LASTEXITCODE) { throw 'Concurrency replay failed' }
    python scripts/test-concurrency-model.py
    if ($LASTEXITCODE) { throw 'Concurrency model failed' }
} finally { Pop-Location }
