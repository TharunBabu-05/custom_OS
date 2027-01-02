[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/hmac-tests | Out-Null
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Wstrict-prototypes -Iinclude `
        tests/hmac_host.c lib/hmac.c lib/sha256.c lib/sha384.c lib/crypto.c -o build/hmac-tests/test-hmac.exe
    if ($LASTEXITCODE) { throw 'HMAC and HKDF test compilation failed' }
    & build/hmac-tests/test-hmac.exe
    if ($LASTEXITCODE) { throw 'HMAC and HKDF cases failed' }
} finally { Pop-Location }
