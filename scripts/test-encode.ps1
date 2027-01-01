[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/encode-tests | Out-Null
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Wstrict-prototypes -iquote user/runtime `
        tests/encode_host.c user/runtime/encode.c -o build/encode-tests/test-encode.exe
    if ($LASTEXITCODE) { throw 'encode test compilation failed' }
    & build/encode-tests/test-encode.exe
    if ($LASTEXITCODE) { throw 'base64, base32, od or checksum-line cases failed' }
} finally { Pop-Location }
