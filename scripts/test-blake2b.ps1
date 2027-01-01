[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/blake2b-tests | Out-Null
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Wstrict-prototypes -Iinclude `
        tests/blake2b_host.c lib/blake2b.c -o build/blake2b-tests/test-blake2b.exe
    if ($LASTEXITCODE) { throw 'BLAKE2b test compilation failed' }
    & build/blake2b-tests/test-blake2b.exe
    if ($LASTEXITCODE) { throw 'BLAKE2b cases failed' }
} finally { Pop-Location }
