[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/json-tests | Out-Null
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Wstrict-prototypes -Iinclude `
        tests/json_patch_host.c lib/json_patch.c lib/json.c -o build/json-tests/test-json-patch.exe
    if ($LASTEXITCODE) { throw 'JSON patch test compilation failed' }
    & build/json-tests/test-json-patch.exe
    if ($LASTEXITCODE) { throw 'JSON Pointer, Patch or Merge Patch cases failed' }
} finally { Pop-Location }
