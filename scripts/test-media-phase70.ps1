param([string]$HostCompiler = 'C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    $dtb = '.dist/rpi5-firmware/bcm2712-rpi-5-b.dtb'
    $dir = Split-Path -Parent $HostCompiler
    if ($dir -and (Test-Path -LiteralPath $dir)) { $env:PATH = "$dir;$env:PATH" }
    $out = Join-Path $ProjectRoot 'build/host/media_phase70_host.exe'
    New-Item -ItemType Directory -Force -Path (Split-Path $out -Parent) | Out-Null
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wstrict-prototypes -Wmissing-prototypes -Iinclude -Itests `
        tests/media_phase70_host.c `
        drivers/audio/media_audio.c `
        drivers/display/media_frame.c `
        drivers/display/virtio_gpu.c `
        drivers/irq/bcm2836_irq.c `
        kernel/core/dt_property.c `
        kernel/core/dt_resources.c `
        kernel/memory/mmu_tables.c `
        -o $out
    if ($LASTEXITCODE -ne 0) { throw "Host compile failed with $LASTEXITCODE" }
    if (Test-Path -LiteralPath $dtb) { & $out $dtb } else { & $out }
    if ($LASTEXITCODE -ne 0) { throw "Host test failed with $LASTEXITCODE" }
} finally { Pop-Location }
