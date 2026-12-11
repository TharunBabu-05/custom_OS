[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    $dtb='.dist/rpi5-firmware/bcm2712-rpi-5-b.dtb'
    if (!(Test-Path -LiteralPath $dtb)) { throw "Missing DTB fixture: $dtb" }
    New-Item -ItemType Directory -Force build/watchdog-nvme-tests | Out-Null
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Iinclude `
        tests/watchdog_nvme_host.c drivers/reset/watchdog.c drivers/storage/nvme_core.c `
        kernel/core/dt_property.c kernel/core/dt_resources.c kernel/core/resources.c `
        -o build/watchdog-nvme-tests/test-watchdog-nvme.exe
    if ($LASTEXITCODE -ne 0) { throw 'Watchdog/NVMe host test compilation failed' }
    & ./build/watchdog-nvme-tests/test-watchdog-nvme.exe $dtb
    if ($LASTEXITCODE -ne 0) { throw 'Watchdog/NVMe host tests failed' }
} finally { Pop-Location }
