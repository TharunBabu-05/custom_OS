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
    # The tracing language and probe verifier (task 617).
    $trace=Join-Path $out 'trace-script.exe'
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Iinclude tests/trace_script_host.c lib/trace_script.c lib/probe_vm.c -o $trace
    if ($LASTEXITCODE) { throw 'Tracing script test compilation failed' }
    & $trace
    if ($LASTEXITCODE) { throw 'Tracing script tests failed' }
    # Runtime security monitor rules (task 597).
    $secmon = Join-Path $out 'secmon_host.exe'
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Iinclude tests/secmon_host.c lib/secmon.c -o $secmon
    if ($LASTEXITCODE) { throw 'Security monitor test compilation failed' }
    & $secmon
    if ($LASTEXITCODE) { throw 'Security monitor tests failed' }
    python scripts/test-concurrency-model.py
    if ($LASTEXITCODE) { throw 'Concurrency model failed' }
} finally { Pop-Location }
