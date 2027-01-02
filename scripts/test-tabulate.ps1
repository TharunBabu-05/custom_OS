[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/tabulate-tests | Out-Null
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Wstrict-prototypes `
        -iquote user/runtime tests/tabulate_host.c user/runtime/tabulate.c -o build/tabulate-tests/test-tabulate.exe
    if ($LASTEXITCODE) { throw 'tabulate test compilation failed' }
    & build/tabulate-tests/test-tabulate.exe
    if ($LASTEXITCODE) { throw 'column or tsort cases failed' }
} finally { Pop-Location }
