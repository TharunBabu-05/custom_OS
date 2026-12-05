[CmdletBinding()]
param([switch]$Test)
$ErrorActionPreference='Stop'
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    $clang=Join-Path $ProjectRoot '.dist/msys-clang/clang64/bin/clang.exe'
    if (!(Test-Path -LiteralPath $clang)) { $clang=(Get-Command clang -ErrorAction Stop).Source }
    $out='build/riscv64-virt'
    New-Item -ItemType Directory -Force -Path $out | Out-Null
    $elf="$out/kernel.elf"
    & $clang --target=riscv64-none-elf -march=rv64gc -mabi=lp64 -mcmodel=medany -ffreestanding -fno-stack-protector -O2 -Wall -Wextra -Werror -nostdlib -fuse-ld=lld -Iinclude '-Wl,-T,linker/riscv64-virt.ld' arch/riscv64/start.S arch/riscv64/virt.c kernel/scheduler/run_queue.c -o $elf
    if ($LASTEXITCODE) { throw 'RV64 build failed' }
    if ($Test) {
        $qemu=Join-Path (Split-Path -Parent $QemuExe) 'qemu-system-riscv64.exe'
        $log="$out/boot.log"
        $p=Start-Process $qemu -ArgumentList "-machine virt -smp 1 -m 128M -nographic -monitor none -kernel $elf" -WindowStyle Hidden -RedirectStandardOutput $log -RedirectStandardError "$out/boot.stderr.log" -PassThru
        if (!$p.WaitForExit(15000)) { $p.Kill();$p.WaitForExit();throw 'RV64 guest did not shut down' }
        $capture=Get-Content -LiteralPath $log -Raw
        if ($p.ExitCode -or $capture -notmatch 'PASS: Sv39 enabled' -or
            $capture -notmatch 'PASS: shared C run queue' -or
            $capture -notmatch 'PASS: three SBI supervisor timer interrupts') { throw 'RV64 guest checks failed' }
        $capture
    }
    Write-Output "Built $elf"
} finally { Pop-Location }
