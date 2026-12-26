[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/app-tests | Out-Null
    # Process lifecycle history ring, scheduler queues, lockup policy and timer objects.
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Iinclude tests/process_events_host.c kernel/process/process_events.c -o build/app-tests/test-process-events.exe
    if ($LASTEXITCODE -ne 0) { throw 'Process event test compilation failed' }
    & ./build/app-tests/test-process-events.exe
    if ($LASTEXITCODE -ne 0) { throw 'Process event tests failed' }
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Iinclude tests/deadline_queue_host.c kernel/scheduler/deadline_queue.c -o build/app-tests/test-deadline-queue.exe
    if ($LASTEXITCODE -ne 0) { throw 'Deadline queue test compilation failed' }
    & ./build/app-tests/test-deadline-queue.exe
    if ($LASTEXITCODE -ne 0) { throw 'Deadline queue tests failed' }
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Iinclude tests/run_queue_host.c kernel/scheduler/run_queue.c kernel/scheduler/edf.c -o build/app-tests/test-run-queue.exe
    if ($LASTEXITCODE -ne 0) { throw 'Run queue test compilation failed' }
    & ./build/app-tests/test-run-queue.exe
    if ($LASTEXITCODE -ne 0) { throw 'Run queue tests failed' }
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Iinclude tests/lockup_host.c kernel/scheduler/lockup_policy.c -o build/app-tests/test-lockup.exe
    if ($LASTEXITCODE -ne 0) { throw 'Lockup policy test compilation failed' }
    & ./build/app-tests/test-lockup.exe
    if ($LASTEXITCODE -ne 0) { throw 'Lockup policy tests failed' }
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Iinclude tests/idle_governor_host.c kernel/scheduler/idle_governor.c -o build/app-tests/test-idle-governor.exe
    if ($LASTEXITCODE -ne 0) { throw 'Idle governor test compilation failed' }
    & ./build/app-tests/test-idle-governor.exe
    if ($LASTEXITCODE -ne 0) { throw 'Idle governor tests failed' }
    # Seeded fault injection policy (task 620).
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Iinclude tests/fault_policy_host.c lib/fault_policy.c -o build/app-tests/test-fault-policy.exe
    if ($LASTEXITCODE -ne 0) { throw 'Fault policy test compilation failed' }
    & ./build/app-tests/test-fault-policy.exe
    if ($LASTEXITCODE -ne 0) { throw 'Fault policy tests failed' }
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Iinclude tests/futex_queue_host.c kernel/scheduler/futex_queue.c -o build/app-tests/test-futex-queue.exe
    if ($LASTEXITCODE -ne 0) { throw 'Futex queue test compilation failed' }
    & ./build/app-tests/test-futex-queue.exe
    if ($LASTEXITCODE -ne 0) { throw 'Futex queue tests failed' }
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Iinclude tests/local_socket_host.c network/local_socket.c -o build/app-tests/test-local-socket.exe
    if ($LASTEXITCODE -ne 0) { throw 'Local socket test compilation failed' }
    & ./build/app-tests/test-local-socket.exe
    if ($LASTEXITCODE -ne 0) { throw 'Local socket tests failed' }
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Iinclude tests/page_budget_host.c kernel/process/page_budget.c -o build/app-tests/test-page-budget.exe
    if ($LASTEXITCODE -ne 0) { throw 'Page budget test compilation failed' }
    & ./build/app-tests/test-page-budget.exe
    if ($LASTEXITCODE -ne 0) { throw 'Page budget tests failed' }
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Iinclude tests/user_timers_host.c kernel/process/user_timers.c kernel/scheduler/deadline_queue.c -o build/app-tests/test-user-timers.exe
    if ($LASTEXITCODE -ne 0) { throw 'User timer test compilation failed' }
    & ./build/app-tests/test-user-timers.exe
    if ($LASTEXITCODE -ne 0) { throw 'User timer tests failed' }
} finally { Pop-Location }
