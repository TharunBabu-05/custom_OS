[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/huffman-tests | Out-Null
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Wstrict-prototypes -iquote user/runtime `
        tests/huffman_host.c user/runtime/huffman.c -o build/huffman-tests/test-huffman.exe
    if ($LASTEXITCODE) { throw 'huffman test compilation failed' }
    & build/huffman-tests/test-huffman.exe
    if ($LASTEXITCODE) { throw 'Huffman cases failed' }
} finally { Pop-Location }
