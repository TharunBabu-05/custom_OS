[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/numtheory-tests | Out-Null
    # Numbers built from primes chosen by Python: their factorisations are known independently.
    python scripts/numtheory-vectors.py build/numtheory-tests/vectors.txt
    if ($LASTEXITCODE) { throw 'Factorisation vector generation failed' }
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Wstrict-prototypes -iquote user/runtime `
        tests/numtheory_host.c user/runtime/numtheory.c -o build/numtheory-tests/test-numtheory.exe
    if ($LASTEXITCODE) { throw 'numtheory test compilation failed' }
    & build/numtheory-tests/test-numtheory.exe build/numtheory-tests/vectors.txt
    if ($LASTEXITCODE) { throw 'Factorisation cases failed' }
} finally { Pop-Location }
