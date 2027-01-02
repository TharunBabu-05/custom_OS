[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/markdown-tests | Out-Null
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Wstrict-prototypes `
        -iquote user/runtime tests/markdown_host.c user/runtime/markdown.c -o build/markdown-tests/test-markdown.exe
    if ($LASTEXITCODE) { throw 'markdown test compilation failed' }
    & build/markdown-tests/test-markdown.exe
    if ($LASTEXITCODE) { throw 'Markdown cases failed' }
} finally { Pop-Location }
