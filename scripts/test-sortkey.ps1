[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/sortkey-tests | Out-Null
    # The expected results were produced by GNU coreutils 9.0 sort and uniq and are embedded in the test.
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Wstrict-prototypes -iquote user/runtime `
        tests/sortkey_host.c user/runtime/sortkey.c -o build/sortkey-tests/test-sortkey.exe
    if ($LASTEXITCODE) { throw 'sortkey test compilation failed' }
    & build/sortkey-tests/test-sortkey.exe
    if ($LASTEXITCODE) { throw 'sort and uniq cases failed' }
} finally { Pop-Location }
