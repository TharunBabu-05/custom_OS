[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/graph-tests | Out-Null
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Wstrict-prototypes -iquote user/runtime `
        tests/graph_host.c user/runtime/graph.c -o build/graph-tests/test-graph.exe
    if ($LASTEXITCODE) { throw 'graph test compilation failed' }
    & build/graph-tests/test-graph.exe
    if ($LASTEXITCODE) { throw 'Graph cases failed' }
} finally { Pop-Location }
