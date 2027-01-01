[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/life-tests | Out-Null
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Wstrict-prototypes `
        -iquote user/runtime tests/life_host.c user/runtime/life.c -o build/life-tests/test-life.exe
    if ($LASTEXITCODE) { throw 'life test compilation failed' }
    & build/life-tests/test-life.exe
    if ($LASTEXITCODE) { throw 'Life cases failed' }
} finally { Pop-Location }
