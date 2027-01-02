[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/jfmt-tests | Out-Null
    # Python's json and float are the reference for numbers and documents.
    python scripts/jfmt-vectors.py build/jfmt-tests/vectors.txt
    if ($LASTEXITCODE) { throw 'jfmt vector generation failed' }
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Wstrict-prototypes -Iinclude `
        tests/jfmt_host.c lib/json_format.c lib/bigint.c -o build/jfmt-tests/test-jfmt.exe
    if ($LASTEXITCODE) { throw 'jfmt test compilation failed' }
    & build/jfmt-tests/test-jfmt.exe build/jfmt-tests/vectors.txt
    if ($LASTEXITCODE) { throw 'jfmt cases failed' }
} finally { Pop-Location }
