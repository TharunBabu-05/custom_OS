[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/memory-tests | Out-Null
    $helperFlags=@('-Dmemcpy=ouros_memcpy','-Dmemset=ouros_memset','-Dmemmove=ouros_memmove')
    if (!$env:OUROS_CLANG -and $HostCompiler -notmatch 'clang') { $helperFlags+='-fno-tree-loop-distribute-patterns' }
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Iinclude -ffreestanding -fno-builtin @helperFlags -c lib/memory.c -o build/memory-tests/memory-helpers.o
    if ($LASTEXITCODE -ne 0) { throw 'Memory helper test compilation failed' }
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Iinclude tests/memory_host.c kernel/core/platform_boot.c kernel/memory/fdt_memory.c kernel/memory/map.c kernel/memory/pages.c build/memory-tests/memory-helpers.o -o build/memory-tests/test-memory.exe
    if ($LASTEXITCODE -ne 0) { throw 'Memory host test compilation failed' }
    # A clean runner may only have the Pi DTB. Keep a single path as one argument.
    $dtbs=@(
        '.dist/rpi5-firmware/bcm2712-rpi-5-b.dtb','build/qemu_virt/virt.dtb' |
            Where-Object { Test-Path -LiteralPath $_ -PathType Leaf }
    )
    & ./build/memory-tests/test-memory.exe @dtbs
    if ($LASTEXITCODE -ne 0) { throw 'Memory host tests failed' }
    & "$PSScriptRoot/test-heap.ps1" -HostCompiler $HostCompiler
    & "$PSScriptRoot/test-mmu.ps1" -HostCompiler $HostCompiler
    & "$PSScriptRoot/test-tasks.ps1" -HostCompiler $HostCompiler
} finally { Pop-Location }
