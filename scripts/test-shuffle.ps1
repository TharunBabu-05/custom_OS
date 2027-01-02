[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/shuffle-tests | Out-Null
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Wstrict-prototypes `
        -iquote user/runtime tests/shuffle_host.c user/runtime/shuffle.c -o build/shuffle-tests/test-shuffle.exe
    if ($LASTEXITCODE) { throw 'shuffle test compilation failed' }
    & build/shuffle-tests/test-shuffle.exe
    if ($LASTEXITCODE) { throw 'shuf cases failed' }
} finally { Pop-Location }
