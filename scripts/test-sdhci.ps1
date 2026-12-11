[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/sdhci-tests | Out-Null
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Iinclude `
        tests/sdhci_host.c drivers/storage/sdhci.c -o build/sdhci-tests/test-sdhci.exe
    if ($LASTEXITCODE -ne 0) { throw 'SDHCI host test compilation failed' }
    & ./build/sdhci-tests/test-sdhci.exe
    if ($LASTEXITCODE -ne 0) { throw 'SDHCI host tests failed' }
} finally { Pop-Location }
