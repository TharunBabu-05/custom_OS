[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/image-tests | Out-Null
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Wstrict-prototypes -Iinclude `
        tests/png_write_host.c lib/png_write.c lib/compress.c lib/image_decode.c -o build/image-tests/test-png-write.exe
    if ($LASTEXITCODE) { throw 'PNG writer test compilation failed' }
    & build/image-tests/test-png-write.exe build/image-tests/written.png
    if ($LASTEXITCODE) { throw 'PNG writer round trip failed' }
    python scripts/png-check.py build/image-tests/written.png
    if ($LASTEXITCODE) { throw 'Python rejected the written PNG' }
} finally { Pop-Location }
