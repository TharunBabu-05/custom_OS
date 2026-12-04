[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    $out=(New-Item -ItemType Directory -Force build/btree-tests).FullName
    $exe=Join-Path $out 'btree-host.exe'
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Iinclude tests/btree_host.c lib/btree.c lib/compress.c -o $exe
    if ($LASTEXITCODE) { throw 'B+Tree host compilation failed' }
    & $exe
    if ($LASTEXITCODE) { throw 'B+Tree host test failed' }
} finally { Pop-Location }
