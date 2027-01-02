[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/sieve-tests | Out-Null
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Wstrict-prototypes -iquote user/runtime `
        tests/sieve_host.c user/runtime/sieve.c user/runtime/numtheory.c -o build/sieve-tests/test-sieve.exe
    if ($LASTEXITCODE) { throw 'sieve test compilation failed' }
    & build/sieve-tests/test-sieve.exe
    if ($LASTEXITCODE) { throw 'Prime sieve cases failed' }
} finally { Pop-Location }
