[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/numfmt-tests | Out-Null
    # The expected results were produced by GNU coreutils 9.0 numfmt and are embedded in the test.
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Wstrict-prototypes -Iinclude `
        tests/numfmt_host.c lib/numfmt.c lib/bigint.c -o build/numfmt-tests/test-numfmt.exe
    if ($LASTEXITCODE) { throw 'numfmt test compilation failed' }
    & build/numfmt-tests/test-numfmt.exe
    if ($LASTEXITCODE) { throw 'numfmt cases failed' }
} finally { Pop-Location }
