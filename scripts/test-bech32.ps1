[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/bech32-tests | Out-Null
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Wstrict-prototypes -Iinclude `
        tests/bech32_host.c lib/bech32.c lib/sha256.c -o build/bech32-tests/test-bech32.exe
    if ($LASTEXITCODE) { throw 'bech32 test compilation failed' }
    & build/bech32-tests/test-bech32.exe
    if ($LASTEXITCODE) { throw 'Bech32 and Base58Check cases failed' }
} finally { Pop-Location }
