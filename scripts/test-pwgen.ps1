[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/pwgen-tests | Out-Null
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Wstrict-prototypes -iquote user/runtime `
        tests/pwgen_host.c user/runtime/pwgen.c -o build/pwgen-tests/test-pwgen.exe
    if ($LASTEXITCODE) { throw 'pwgen test compilation failed' }
    & build/pwgen-tests/test-pwgen.exe
    if ($LASTEXITCODE) { throw 'Password generation cases failed' }
} finally { Pop-Location }
