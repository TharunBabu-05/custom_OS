[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/charconv-tests | Out-Null
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Wstrict-prototypes `
        -iquote user/runtime tests/charconv_host.c user/runtime/charconv.c -o build/charconv-tests/test-charconv.exe
    if ($LASTEXITCODE) { throw 'charconv test compilation failed' }
    & build/charconv-tests/test-charconv.exe
    if ($LASTEXITCODE) { throw 'iconv cases failed' }
} finally { Pop-Location }
