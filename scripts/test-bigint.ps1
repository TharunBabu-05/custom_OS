[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/bigint-tests | Out-Null
    # Results computed with Python's integers, independently of the C code.
    python scripts/bigint-vectors.py build/bigint-tests/vectors.txt
    if ($LASTEXITCODE) { throw 'Big-integer vector generation failed' }
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Wstrict-prototypes -Iinclude `
        tests/bigint_host.c lib/bigint.c -o build/bigint-tests/test-bigint.exe
    if ($LASTEXITCODE) { throw 'bigint test compilation failed' }
    & build/bigint-tests/test-bigint.exe build/bigint-tests/vectors.txt
    if ($LASTEXITCODE) { throw 'Big-integer cases failed' }
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Wstrict-prototypes -Iinclude -iquote user/runtime `
        tests/dc_host.c user/runtime/dc_engine.c lib/bigint.c -o build/bigint-tests/test-dc.exe
    if ($LASTEXITCODE) { throw 'dc test compilation failed' }
    & build/bigint-tests/test-dc.exe
    if ($LASTEXITCODE) { throw 'dc cases failed' }
} finally { Pop-Location }
