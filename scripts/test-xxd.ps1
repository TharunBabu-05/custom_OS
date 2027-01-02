[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/xxd-tests | Out-Null
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Wstrict-prototypes `
        -iquote user/runtime tests/xxd_host.c user/runtime/xxd_engine.c -o build/xxd-tests/test-xxd.exe
    if ($LASTEXITCODE) { throw 'xxd test compilation failed' }
    & build/xxd-tests/test-xxd.exe
    if ($LASTEXITCODE) { throw 'xxd cases failed' }
} finally { Pop-Location }
