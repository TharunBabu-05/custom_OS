[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/units-tests | Out-Null
    # Exact Python fractions on a table derived again from NIST's base definitions.
    python scripts/units-vectors.py build/units-tests/vectors.txt
    if ($LASTEXITCODE) { throw 'units vector generation failed' }
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Wstrict-prototypes -Iinclude `
        tests/units_host.c lib/units.c lib/bigint.c -o build/units-tests/test-units.exe
    if ($LASTEXITCODE) { throw 'units test compilation failed' }
    & build/units-tests/test-units.exe build/units-tests/vectors.txt
    if ($LASTEXITCODE) { throw 'units cases failed' }
} finally { Pop-Location }
