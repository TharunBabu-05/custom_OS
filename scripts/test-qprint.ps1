[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/qprint-tests | Out-Null
    # Encodings and decodings from Python's quopri: independent of the C code.
    python scripts/qprint-vectors.py build/qprint-tests/vectors.txt
    if ($LASTEXITCODE) { throw 'qprint vector generation failed' }
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Wstrict-prototypes -iquote user/runtime `
        tests/qprint_host.c user/runtime/qprint.c -o build/qprint-tests/test-qprint.exe
    if ($LASTEXITCODE) { throw 'qprint test compilation failed' }
    & build/qprint-tests/test-qprint.exe build/qprint-tests/vectors.txt
    if ($LASTEXITCODE) { throw 'Quoted-printable cases failed' }
} finally { Pop-Location }
