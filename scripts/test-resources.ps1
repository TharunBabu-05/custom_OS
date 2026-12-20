[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    $out=(New-Item -ItemType Directory -Force build/platform-tests).FullName
    $fixture=Join-Path $out 'resources-host.exe'
    & $HostCompiler -std=c11 -Os -Wall -Wextra -Werror -Iinclude tests/resources_host.c kernel/core/resources.c -o $fixture
    if ($LASTEXITCODE) { throw 'Resource registry native test build failed' }
    & $fixture
    if ($LASTEXITCODE) { throw 'Resource registry native tests failed' }
    $driverFixture=Join-Path $out 'driver-foundations-host.exe'
    & $HostCompiler -std=c11 -Os -Wall -Wextra -Werror -Iinclude tests/driver_foundations_host.c kernel/core/device_binding.c drivers/platform/dma_mapping.c drivers/pci/ecam.c kernel/core/dt_property.c kernel/core/dt_resources.c -o $driverFixture
    if ($LASTEXITCODE) { throw 'Driver foundations native test build failed' }
    & $driverFixture
    if ($LASTEXITCODE) { throw 'Driver foundations native tests failed' }
} finally { Pop-Location }
