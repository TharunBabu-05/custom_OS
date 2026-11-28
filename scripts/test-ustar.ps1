[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/app-tests | Out-Null
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Iinclude -Iuser/runtime tests/ustar_host.c user/runtime/ustar.c -o build/app-tests/test-ustar.exe
    if ($LASTEXITCODE -ne 0) { throw 'ustar test compilation failed' }
    & ./build/app-tests/test-ustar.exe
    if ($LASTEXITCODE -ne 0) { throw 'ustar tests failed' }
} finally { Pop-Location }
