[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    $dtb='.dist/rpi5-firmware/bcm2712-rpi-5-b.dtb'
    if (!(Test-Path -LiteralPath $dtb)) { throw "Missing DTB fixture: $dtb" }
    New-Item -ItemType Directory -Force build/bt-hci-tests | Out-Null
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Iinclude `
        tests/bt_hci_host.c drivers/uart/bt_hci.c kernel/core/dt_property.c `
        kernel/core/dt_resources.c kernel/core/resources.c `
        -o build/bt-hci-tests/test-bt-hci.exe
    if ($LASTEXITCODE -ne 0) { throw 'BT HCI host test compilation failed' }
    & ./build/bt-hci-tests/test-bt-hci.exe $dtb
    if ($LASTEXITCODE -ne 0) { throw 'BT HCI host tests failed' }
} finally { Pop-Location }
