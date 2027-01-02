[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/textcols-tests | Out-Null
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Wstrict-prototypes -iquote user/runtime `
        tests/textcols_host.c user/runtime/textcols.c -o build/textcols-tests/test-textcols.exe
    if ($LASTEXITCODE) { throw 'textcols test compilation failed' }
    & build/textcols-tests/test-textcols.exe
    if ($LASTEXITCODE) { throw 'Column and line tool cases failed' }
} finally { Pop-Location }
