[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/shutil-tests | Out-Null
    # C99 stdio on MinGW, so %e prints two exponent digits as OurOS libc does.
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Wstrict-prototypes -D__USE_MINGW_ANSI_STDIO=1 `
        -iquote user/runtime tests/shutil_host.c user/runtime/shutil.c -o build/shutil-tests/test-shutil.exe
    if ($LASTEXITCODE) { throw 'shutil test compilation failed' }
    & build/shutil-tests/test-shutil.exe
    if ($LASTEXITCODE) { throw 'printf, seq or xargs cases failed' }
} finally { Pop-Location }
