[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/checksums-tests | Out-Null
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Wstrict-prototypes `
        -iquote user/runtime tests/checksums_host.c user/runtime/checksums.c -o build/checksums-tests/test-checksums.exe
    if ($LASTEXITCODE) { throw 'checksums test compilation failed' }
    & build/checksums-tests/test-checksums.exe
    if ($LASTEXITCODE) { throw 'cksum or sum cases failed' }
} finally { Pop-Location }
