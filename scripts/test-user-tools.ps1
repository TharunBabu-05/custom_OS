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
    # libc time zones (task 591).
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Iinclude -Iuser/runtime tests/tz_host.c user/runtime/tz.c -o build/app-tests/test-tz.exe
    if ($LASTEXITCODE) { throw 'Time zone host compilation failed' }
    & ./build/app-tests/test-tz.exe
    if ($LASTEXITCODE) { throw 'Time zone host tests failed' }
} finally { Pop-Location }
