[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/hexrec-tests | Out-Null
    # Intel HEX and S-record files built by Python: independent of the C writer.
    python scripts/hexrec-vectors.py build/hexrec-tests/vectors.txt
    if ($LASTEXITCODE) { throw 'hexrec vector generation failed' }
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Wstrict-prototypes -iquote user/runtime `
        tests/hexrec_host.c user/runtime/hexrec.c -o build/hexrec-tests/test-hexrec.exe
    if ($LASTEXITCODE) { throw 'hexrec test compilation failed' }
    & build/hexrec-tests/test-hexrec.exe build/hexrec-tests/vectors.txt
    if ($LASTEXITCODE) { throw 'Intel HEX and S-record cases failed' }
} finally { Pop-Location }
