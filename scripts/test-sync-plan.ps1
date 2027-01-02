[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/sync-plan-tests | Out-Null
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Wstrict-prototypes -Iinclude -iquote user/runtime `
        tests/sync_plan_host.c user/runtime/sync_plan.c lib/sha256.c -o build/sync-plan-tests/test-sync-plan.exe
    if ($LASTEXITCODE) { throw 'sync_plan test compilation failed' }
    & build/sync-plan-tests/test-sync-plan.exe
    if ($LASTEXITCODE) { throw 'usync plan cases failed' }
} finally { Pop-Location }
