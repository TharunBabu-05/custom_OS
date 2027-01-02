[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/filesplit-tests | Out-Null
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Wstrict-prototypes -iquote user/runtime/posix `
        -iquote user/runtime tests/filesplit_host.c user/runtime/filesplit.c user/runtime/regex.c -o build/filesplit-tests/test-filesplit.exe
    if ($LASTEXITCODE) { throw 'filesplit test compilation failed' }
    & build/filesplit-tests/test-filesplit.exe
    if ($LASTEXITCODE) { throw 'split or csplit cases failed' }
} finally { Pop-Location }
