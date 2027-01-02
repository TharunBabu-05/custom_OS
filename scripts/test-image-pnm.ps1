[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/image-tests | Out-Null
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Wstrict-prototypes -Iinclude `
        tests/image_pnm_host.c lib/image_pnm.c -o build/image-tests/test-image-pnm.exe
    if ($LASTEXITCODE) { throw 'Netpbm test compilation failed' }
    & build/image-tests/test-image-pnm.exe
    if ($LASTEXITCODE) { throw 'Netpbm or BMP cases failed' }
} finally { Pop-Location }
