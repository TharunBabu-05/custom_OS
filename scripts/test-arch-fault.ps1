[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/arch-tests | Out-Null
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Iinclude tests/arch_fault_host.c -o build/arch-tests/test-arch-fault.exe
    if ($LASTEXITCODE -ne 0) { throw 'Architecture fault decoding compilation failed' }
    & ./build/arch-tests/test-arch-fault.exe
    if ($LASTEXITCODE -ne 0) { throw 'Architecture fault decoding tests failed' }
} finally { Pop-Location }
