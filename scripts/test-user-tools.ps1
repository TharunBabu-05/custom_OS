[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/app-tests | Out-Null
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Iinclude -Iuser/runtime tests/user_tools_host.c user/runtime/dir_walk.c user/runtime/text_io.c -o build/app-tests/test-user-tools.exe
    if ($LASTEXITCODE) { throw 'User tools host compilation failed' }
    & ./build/app-tests/test-user-tools.exe
    if ($LASTEXITCODE) { throw 'User tools host tests failed' }
} finally { Pop-Location }
