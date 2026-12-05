[CmdletBinding()]
param([switch]$Test)
$ErrorActionPreference='Stop'
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    $clang=if ($env:OUROS_CLANG) { $env:OUROS_CLANG } else {
        Join-Path $ProjectRoot '.dist/msys-clang/clang64/bin/clang.exe'
    }
    if (!(Test-Path -LiteralPath $clang)) { $clang=(Get-Command clang -ErrorAction Stop).Source }
    $out='build/riscv64-virt'
    New-Item -ItemType Directory -Force -Path $out | Out-Null
    $elf="$out/kernel.elf"
    & $clang --target=riscv64-none-elf -march=rv64gc -mabi=lp64 -mcmodel=medany `
        -mno-relax -msmall-data-limit=0 -ffreestanding -fno-stack-protector -O2 -Wall -Wextra -Werror `
        -nostdlib -fuse-ld=lld "-B$(Split-Path -Parent $clang)" -Iinclude '-Wl,-T,linker/riscv64-virt.ld' `
        arch/riscv64/start.S arch/riscv64/virt.c arch/riscv64/plic.c arch/riscv64/smp.c arch/riscv64/user.c `
        tests/riscv64_user.c kernel/scheduler/run_queue.c -o $elf
    if ($LASTEXITCODE) { throw 'RV64 build failed' }
    $objcopy=Join-Path (Split-Path -Parent $clang) 'llvm-objcopy.exe'
    if (!(Test-Path -LiteralPath $objcopy)) { $objcopy=(Get-Command llvm-objcopy -ErrorAction Stop).Source }
    $image="$out/OurOS-QEMU-RV64.img"
    & $objcopy -O binary $elf $image
    if ($LASTEXITCODE) { throw 'RV64 flat image build failed' }
    if ($Test) {
        $qemu=Join-Path (Split-Path -Parent $QemuExe) 'qemu-system-riscv64.exe'
        python scripts/test-riscv64.py $qemu $elf
        if ($LASTEXITCODE) { throw 'RV64 ELF guest checks failed' }
        python scripts/test-riscv64.py $qemu $image
        if ($LASTEXITCODE) { throw 'RV64 flat image guest checks failed' }
    }
    Write-Output "Built $elf"
    Write-Output "Built $image"
} finally { Pop-Location }
