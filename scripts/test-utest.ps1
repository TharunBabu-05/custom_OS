[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/utest-tests | Out-Null
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Wstrict-prototypes -iquote user/runtime `
        tests/utest_host.c user/runtime/utest.c user/runtime/utest_suites.c user/runtime/checksums.c `
        user/runtime/shuffle.c user/runtime/look.c -o build/utest-tests/test-utest.exe
    if ($LASTEXITCODE) { throw 'utest test compilation failed' }
    & build/utest-tests/test-utest.exe
    if ($LASTEXITCODE) { throw 'utest cases failed' }
} finally { Pop-Location }
