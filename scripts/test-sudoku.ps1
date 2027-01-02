[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/sudoku-tests | Out-Null
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Wstrict-prototypes -iquote user/runtime `
        tests/sudoku_host.c user/runtime/sudoku.c -o build/sudoku-tests/test-sudoku.exe
    if ($LASTEXITCODE) { throw 'sudoku test compilation failed' }
    & build/sudoku-tests/test-sudoku.exe
    if ($LASTEXITCODE) { throw 'Sudoku cases failed' }
} finally { Pop-Location }
