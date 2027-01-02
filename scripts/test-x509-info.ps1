[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/x509-info-tests | Out-Null
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Wstrict-prototypes -Iinclude `
        tests/x509_info_host.c lib/x509_info.c lib/sha256.c -o build/x509-info-tests/test-x509-info.exe
    if ($LASTEXITCODE) { throw 'Certificate printing test compilation failed' }
    & build/x509-info-tests/test-x509-info.exe
    if ($LASTEXITCODE) { throw 'Certificate printing cases failed' }
} finally { Pop-Location }
