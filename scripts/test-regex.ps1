[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/regex-tests | Out-Null
    # -iquote: regex.h comes from the OurOS headers, stdio.h from the host.
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Wstrict-prototypes -iquote user/runtime/posix `
        tests/regex_host.c user/runtime/regex.c -o build/regex-tests/test-regex.exe
    if ($LASTEXITCODE) { throw 'Regex test compilation failed' }
    & build/regex-tests/test-regex.exe
    if ($LASTEXITCODE) { throw 'Regex conformance cases failed' }
} finally { Pop-Location }
