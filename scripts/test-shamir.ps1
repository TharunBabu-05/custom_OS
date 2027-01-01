[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/shamir-tests | Out-Null
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Wstrict-prototypes -Iinclude `
        tests/shamir_host.c lib/shamir.c -o build/shamir-tests/test-shamir.exe
    if ($LASTEXITCODE) { throw 'Shamir test compilation failed' }
    & build/shamir-tests/test-shamir.exe
    if ($LASTEXITCODE) { throw 'Shamir secret sharing cases failed' }
} finally { Pop-Location }
