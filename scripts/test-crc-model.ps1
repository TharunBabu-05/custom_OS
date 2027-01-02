[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/crc-model-tests | Out-Null
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Wstrict-prototypes -Iinclude `
        tests/crc_model_host.c lib/crc_model.c -o build/crc-model-tests/test-crc-model.exe
    if ($LASTEXITCODE) { throw 'CRC model test compilation failed' }
    & build/crc-model-tests/test-crc-model.exe
    if ($LASTEXITCODE) { throw 'CRC model cases failed' }
} finally { Pop-Location }
