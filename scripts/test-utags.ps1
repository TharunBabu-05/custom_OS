[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/utags-tests | Out-Null
    # The expected tags come from Clang's AST (scripts/utags-expected.py).
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Wstrict-prototypes -iquote user/runtime `
        tests/utags_host.c user/runtime/ctags.c -o build/utags-tests/test-utags.exe
    if ($LASTEXITCODE) { throw 'utags test compilation failed' }
    & build/utags-tests/test-utags.exe
    if ($LASTEXITCODE) { throw 'utags cases failed' }
} finally { Pop-Location }
