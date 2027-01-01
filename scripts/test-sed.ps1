[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/sed-tests | Out-Null
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Wstrict-prototypes -iquote user/runtime/posix `
        -iquote user/runtime tests/sed_host.c user/runtime/sed_engine.c user/runtime/regex.c -o build/sed-tests/test-sed.exe
    if ($LASTEXITCODE) { throw 'sed test compilation failed' }
    & build/sed-tests/test-sed.exe
    if ($LASTEXITCODE) { throw 'sed cases failed' }
} finally { Pop-Location }
