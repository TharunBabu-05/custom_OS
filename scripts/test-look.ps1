[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/look-tests | Out-Null
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Wstrict-prototypes `
        -iquote user/runtime tests/look_host.c user/runtime/look.c -o build/look-tests/test-look.exe
    if ($LASTEXITCODE) { throw 'look test compilation failed' }
    & build/look-tests/test-look.exe
    if ($LASTEXITCODE) { throw 'look cases failed' }
} finally { Pop-Location }
