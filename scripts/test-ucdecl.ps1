[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/ucdecl-tests | Out-Null
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Wstrict-prototypes -iquote user/runtime `
        tests/ucdecl_host.c user/runtime/cdecl.c -o build/ucdecl-tests/test-ucdecl.exe
    if ($LASTEXITCODE) { throw 'ucdecl test compilation failed' }
    & build/ucdecl-tests/test-ucdecl.exe build/ucdecl-tests/declarations.c
    if ($LASTEXITCODE) { throw 'ucdecl cases failed' }
    # The C written back must be valid C to the compiler itself.
    & $HostCompiler -std=c11 -fsyntax-only build/ucdecl-tests/declarations.c
    if ($LASTEXITCODE) { throw 'ucdecl wrote declarations the C compiler refuses' }
} finally { Pop-Location }
