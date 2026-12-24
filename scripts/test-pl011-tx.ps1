[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/uart-tests | Out-Null
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -DOUROS_ARCH_STUB -DOUROS_PL011_HOST_TEST -DOUROS_CONSOLE_TX_RING -Iinclude tests/pl011_tx_host.c drivers/uart/pl011.c -o build/uart-tests/test-pl011-tx.exe
    if ($LASTEXITCODE -ne 0) { throw 'Console TX ring compilation failed' }
    & ./build/uart-tests/test-pl011-tx.exe
    if ($LASTEXITCODE -ne 0) { throw 'Console TX ring tests failed' }
} finally { Pop-Location }
