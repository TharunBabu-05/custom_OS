[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/filetype-tests | Out-Null
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Wstrict-prototypes `
        -iquote user/runtime tests/filetype_host.c user/runtime/filetype.c -o build/filetype-tests/test-filetype.exe
    if ($LASTEXITCODE) { throw 'filetype test compilation failed' }
    & build/filetype-tests/test-filetype.exe
    if ($LASTEXITCODE) { throw 'file or strings cases failed' }
} finally { Pop-Location }
