[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/umaze-tests | Out-Null
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Wstrict-prototypes -iquote user/runtime `
        tests/umaze_host.c user/runtime/maze.c user/runtime/shuffle.c -o build/umaze-tests/test-umaze.exe
    if ($LASTEXITCODE) { throw 'umaze test compilation failed' }
    & build/umaze-tests/test-umaze.exe
    if ($LASTEXITCODE) { throw 'umaze cases failed' }
} finally { Pop-Location }
