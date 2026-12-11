[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    $dtb='.dist/rpi5-firmware/bcm2712-rpi-5-b.dtb'
    if (!(Test-Path -LiteralPath $dtb)) { throw "Missing DTB fixture: $dtb" }
    New-Item -ItemType Directory -Force build/gpio-bus-tests | Out-Null
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Iinclude `
        tests/gpio_bus_host.c drivers/gpio/pl061.c drivers/gpio/rp1_bus.c `
        kernel/core/dt_property.c kernel/core/dt_resources.c kernel/core/resources.c `
        -o build/gpio-bus-tests/test-gpio-bus.exe
    if ($LASTEXITCODE -ne 0) { throw 'GPIO/bus host test compilation failed' }
    & ./build/gpio-bus-tests/test-gpio-bus.exe $dtb
    if ($LASTEXITCODE -ne 0) { throw 'GPIO/bus host tests failed' }
} finally { Pop-Location }
