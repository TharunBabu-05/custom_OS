[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/kdf-tests | Out-Null
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Wstrict-prototypes -Iinclude `
        tests/kdf_host.c lib/kdf.c lib/sha256.c -o build/kdf-tests/test-kdf.exe
    if ($LASTEXITCODE) { throw 'PBKDF2 and scrypt test compilation failed' }
    & build/kdf-tests/test-kdf.exe
    if ($LASTEXITCODE) { throw 'PBKDF2 and scrypt cases failed' }
} finally { Pop-Location }
