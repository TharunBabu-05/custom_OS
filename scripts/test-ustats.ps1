[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/ustats-tests | Out-Null
    # Python's statistics module on Decimal data.
    python scripts/ustats-vectors.py build/ustats-tests/vectors.txt
    if ($LASTEXITCODE) { throw 'ustats vector generation failed' }
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Wstrict-prototypes -Iinclude `
        tests/ustats_host.c lib/ustats.c lib/bigint.c -o build/ustats-tests/test-ustats.exe
    if ($LASTEXITCODE) { throw 'ustats test compilation failed' }
    & build/ustats-tests/test-ustats.exe build/ustats-tests/vectors.txt
    if ($LASTEXITCODE) { throw 'ustats cases failed' }
} finally { Pop-Location }
