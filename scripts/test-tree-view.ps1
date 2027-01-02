[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/tree-view-tests | Out-Null
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Wstrict-prototypes -iquote user/runtime `
        tests/tree_view_host.c user/runtime/tree_view.c -o build/tree-view-tests/test-tree-view.exe
    if ($LASTEXITCODE) { throw 'tree_view test compilation failed' }
    & build/tree-view-tests/test-tree-view.exe
    if ($LASTEXITCODE) { throw 'tree layout cases failed' }
} finally { Pop-Location }
