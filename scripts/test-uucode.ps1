[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/uucode-tests | Out-Null
    # Encodings built with Python's binascii: independent of the C encoder.
    python scripts/uucode-vectors.py build/uucode-tests/vectors.txt
    if ($LASTEXITCODE) { throw 'uucode vector generation failed' }
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Wstrict-prototypes -iquote user/runtime `
        tests/uucode_host.c user/runtime/uucode.c -o build/uucode-tests/test-uucode.exe
    if ($LASTEXITCODE) { throw 'uucode test compilation failed' }
    & build/uucode-tests/test-uucode.exe build/uucode-tests/vectors.txt
    if ($LASTEXITCODE) { throw 'uuencode and uudecode cases failed' }
} finally { Pop-Location }
