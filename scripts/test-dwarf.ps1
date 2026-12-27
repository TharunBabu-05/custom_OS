[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    # The fixture is AArch64 code from the Arm toolchain, so the reader sees
    # what GCC emits for OurOS programs (task 605).
    $arm=Get-ChildItem .dist -Directory -Filter 'arm-gnu-toolchain*' | Select-Object -First 1
    if (!$arm) { throw 'DWARF host tests need the Arm GNU toolchain in .dist (scripts/setup-windows.ps1)' }
    $gcc=Join-Path $arm.FullName 'bin/aarch64-none-elf-gcc.exe'
    New-Item -ItemType Directory -Force build/dwarf-tests | Out-Null
    & $gcc -std=c11 -g -O0 -ffreestanding -nostdlib -fno-pie -fno-unwind-tables -fno-asynchronous-unwind-tables `
        -mgeneral-regs-only '-Wl,--build-id=none,-Ttext=0x400000,-e,start' tests/fixtures/dwarf_sample.c -o build/dwarf-tests/sample.elf
    if ($LASTEXITCODE) { throw 'DWARF fixture build failed' }
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Iinclude -Iuser/runtime tests/dwarf_host.c `
        user/runtime/dwarf.c -o build/dwarf-tests/test-dwarf.exe
    if ($LASTEXITCODE) { throw 'DWARF host test compilation failed' }
    & ./build/dwarf-tests/test-dwarf.exe build/dwarf-tests/sample.elf tests/fixtures/dwarf_sample.c
    if ($LASTEXITCODE) { throw 'DWARF host tests failed' }
} finally { Pop-Location }
