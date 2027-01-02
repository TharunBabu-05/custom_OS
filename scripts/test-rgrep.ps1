[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/rgrep-tests | Out-Null
    # The reference walk: Python's re and fnmatch over the same tree.
    python scripts/rgrep-vectors.py build/rgrep-tests/vectors.txt
    if ($LASTEXITCODE) { throw 'rgrep vector generation failed' }
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Wstrict-prototypes -iquote user/runtime `
        -iquote user/runtime/posix tests/rgrep_host.c user/runtime/rgrep_engine.c user/runtime/regex.c `
        -o build/rgrep-tests/test-rgrep.exe
    if ($LASTEXITCODE) { throw 'rgrep test compilation failed' }
    & build/rgrep-tests/test-rgrep.exe build/rgrep-tests/vectors.txt
    if ($LASTEXITCODE) { throw 'rgrep cases failed' }
} finally { Pop-Location }
