[CmdletBinding()]
param([ValidateSet('check','virt','rpi5','rpi_zero2w','handoff-test')][string]$Target = 'check',
      [ValidateSet('debug','header')][string]$Console = 'debug',[switch]$KeepBuildFiles,[switch]$Rebuild,
      [ValidateSet('Gcc','Clang')][string]$Compiler='Gcc',[string]$ClangDirectory,
      [switch]$DebugMemory,[switch]$DataRaces,[switch]$KernelCoverage,[string[]]$ExecPublicKey,[string[]]$PackageTrustPin,
      [ValidateSet('diagnostic','release')][string]$KernelProfile='diagnostic',
      [ValidateSet('auto','on','off')][string]$ThreadKernelStacks='auto',
      [ValidateSet('auto','on','off')][string]$Asid16='auto',
      [ValidateSet('auto','on','off')][string]$RoAfterInit='auto',
      [ValidateSet('auto','on','off')][string]$BranchProtection='auto',
      [ValidateSet('auto','on','off')][string]$Kaslr='auto',
      [ValidateSet('auto','on','off')][string]$Tickless='auto',
      [ValidateSet('auto','on','off')][string]$Lockup='auto',
      [ValidateSet('auto','on','off')][string]$IdleStates='auto',
      [ValidateSet('auto','on','off')][string]$FaultInject='auto',
      [ValidateSet('auto','on','off')][string]$ConsoleTxRing='auto')
. "$PSScriptRoot/windows-tools.ps1"
. "$PSScriptRoot/compact-symbols.ps1"
. "$PSScriptRoot/reproducible.ps1"
# Incremental compilation: an object is current when its recorded command
# line matches and it is newer than its source and every header that GCC
# listed in the dependency file. Any doubt recompiles. -Rebuild forces all.
function Test-ObjectCurrent([string]$Object,[string]$CommandLine) {
    $deps="$Object.d";$cmd="$Object.cmd"
    if (!(Test-Path -LiteralPath $Object) -or !(Test-Path -LiteralPath $deps) -or !(Test-Path -LiteralPath $cmd)) { return $false }
    if ((Get-Content -Raw -LiteralPath $cmd) -cne $CommandLine) { return $false }
    $built=(Get-Item -LiteralPath $Object).LastWriteTimeUtc
    # Make output: "object: dep dep \" continuation lines; Windows drive
    # colons appear only inside paths, after the first "object:" separator.
    $text=(Get-Content -Raw -LiteralPath $deps) -replace '\\\r?\n',' '
    $colon=$text.IndexOf(': ')
    if ($colon -lt 0) { return $false }
    foreach ($dependency in ($text.Substring($colon+2) -split '\s+' | Where-Object { $_ })) {
        $path=$dependency -replace '\\ ',' '
        if (!(Test-Path -LiteralPath $path)) { return $false }
        if ((Get-Item -LiteralPath $path).LastWriteTimeUtc -ge $built) { return $false }
    }
    return $true
}
. "$PSScriptRoot/rpi5-profile.ps1"
if ($Console -eq 'header' -and $Target -ne 'rpi5') { throw '-Console header requires -Target rpi5' }
# -DataRaces (task 566) is a -DebugMemory kernel with the data race detector
# instead of the address sanitizer: GCC cannot combine the two.
if ($DataRaces) { $DebugMemory=$true }
# -KernelCoverage (task 618) records every basic block the kernel runs in
# kcov_map; QEMU tests save it through QMP (scripts/kcov/sitecustomize.py).
if ($KernelCoverage -and ($Target -notin @('virt','handoff-test') -or $Compiler -ne 'Gcc' -or $DebugMemory)) {
    throw '-KernelCoverage requires the GCC QEMU virt or handoff-test target without -DebugMemory.'
}
if ($DebugMemory -and ($Target -notin @('virt','handoff-test') -or $Compiler -ne 'Gcc')) {
    throw '-DebugMemory requires the GCC QEMU virt or handoff-test target.'
}
Push-Location $ProjectRoot
try {
    # Stamp the source commit into the kernel banner. The header is generated
    # only when its content changes so incremental builds stay incremental.
    $buildCommit=Get-OurOSSourceCommit $ProjectRoot
    $generated=Join-Path $ProjectRoot 'build/generated'
    New-Item -ItemType Directory -Force -Path $generated | Out-Null
    $headerLines=@('#ifndef OUROS_BUILD_H','#define OUROS_BUILD_H')
    if ($buildCommit) { $headerLines+="#define OUROS_BUILD_COMMIT `"$buildCommit`"" }
    $headerLines+='#endif'
    $header=($headerLines -join "`n")+"`n"
    $headerPath=Join-Path $generated 'ouros-build.h'
    if (!(Test-Path -LiteralPath $headerPath) -or
        ([IO.File]::ReadAllText($headerPath) -cne $header)) {
        [IO.File]::WriteAllText($headerPath,$header,[Text.UTF8Encoding]::new($false))
    }
    $common = @('-std=c11','-O2','-g','-Wall','-Wextra','-Werror','-Wstrict-prototypes',
        '-ffreestanding','-fno-builtin','-fno-stack-protector','-fno-pic','-fno-pie',
        '-fno-unwind-tables','-fno-asynchronous-unwind-tables','-mgeneral-regs-only',
        '-mstrict-align','-mno-outline-atomics','-mabi=lp64','-mlittle-endian',
        '-fno-tree-loop-distribute-patterns','-Iinclude','-Ibuild/generated') + @(Get-OurOSBuildFlags $ProjectRoot)
    function Verify-Elf([string]$Directory, [string]$Stem) {
        $elf = "$Directory/$Stem.elf"
        $headers = Invoke-Tool readelf @('-h','-l','-d',$elf)
        $headers | Set-Content -Encoding ASCII "$Directory/readelf.txt"
        $undefined = Invoke-Tool nm @('-u',$elf)
        Set-Content -Encoding ASCII "$Directory/undefined.txt" -Value ($undefined -join "`n")
        $headerText = $headers -join "`n"
        if ($headerText -notmatch 'Class:\s+ELF64' -or $headerText -notmatch 'Machine:\s+AArch64' -or
            $headerText -notmatch 'Type:\s+EXEC' -or $headerText -notmatch 'Data:.*little endian' -or
            $headerText -cmatch 'INTERP|NEEDED|DYNAMIC' -or $undefined) { throw "Invalid freestanding ELF: $elf" }
        Invoke-Tool objdump @('-d',$elf) | Set-Content -Encoding ASCII "$Directory/disassembly.txt"
        Invoke-Tool objcopy @('-O','binary',$elf,"$Directory/$Stem.bin")
        if ((Get-Item "$Directory/$Stem.bin").Length -eq 0) { throw 'Empty binary' }
    }
    if ($Target -eq 'check') {
        foreach ($board in @('rpi_zero2w','rpi5')) {
            $cpu = if ($board -eq 'rpi5') { 'cortex-a76' } else { 'cortex-a53' }
            $out = "build/toolchain/$board"
            New-Item -ItemType Directory -Force -Path $out | Out-Null
            ($common + "-mcpu=$cpu") -join ' ' | Set-Content -Encoding ASCII "$out/flags.txt"
            Invoke-Tool gcc ($common + @("-mcpu=$cpu",'-c','tests/toolchain/probe.c','-o',"$out/probe.o"))
            Invoke-Tool gcc @("-mcpu=$cpu",'-g','-c','tests/toolchain/probe.S','-o',"$out/probe-asm.o")
            Invoke-Tool ld @('--build-id=none','--no-undefined','-T','tests/toolchain/probe.ld',"-Map=$out/probe.map",'-o',"$out/probe.elf","$out/probe.o","$out/probe-asm.o")
            Verify-Elf $out 'probe'
            Write-Output "PASS: ${board}: freestanding ELF64 AArch64; no unresolved symbols or dynamic runtime."
        }
        Invoke-Tool gcc @('--version') | Set-Content -Encoding ASCII 'build/toolchain/compiler.txt'
        Invoke-Tool gdb @('--version') | Set-Content -Encoding ASCII 'build/toolchain/gdb.txt'
        Write-Output 'Compiler checks only: probe binaries are NOT bootable kernels.'
    } else {
        $common+=@('-ffunction-sections','-fdata-sections','-fno-omit-frame-pointer','-fno-optimize-sibling-calls')
        $boardSource='boards/qemu_virt/board.c'
        $entrySource='arch/aarch64/boot/start.S'
        $linker='linker/qemu_virt.ld'
        $cpu='cortex-a53'
        $linkOptions=@()
        $out='build/qemu_virt'
        if ($Target -ne 'virt') {
            $out="build/$Target"
            $entrySource='arch/aarch64/boot/firmware.S'
            $linker='linker/rpi5.ld'
            if ($Target -eq 'rpi5') {
                $cpu='cortex-a76'
                $boardSource='boards/rpi5/board.c'
                # Keep instruction padding small on the Pi image.
                $common+=@('-DOUROS_PI5=1','-fno-align-functions','-fno-align-jumps','-fno-align-labels','-fno-align-loops')
            } elseif ($Target -eq 'rpi_zero2w') {
                $cpu='cortex-a53'
                $boardSource='boards/rpi_zero2w/board.c'
                $linker='linker/rpi_zero2w.ld'
                $common+=@('-DOUROS_RPI_ZERO2W=1','-fno-align-functions','-fno-align-jumps','-fno-align-labels','-fno-align-loops')
            }
            else { $linkOptions=@('--defsym=BOOT_TEST_BASE=0x40080000') }
        }
        if ($Target -eq 'rpi5' -and $Console -eq 'header') {
            $out='build/rpi5-header'
            $common+='-DOUROS_RPI5_HEADER_UART=1'
        }
        if ($Compiler -eq 'Clang') { $out=$out.Replace('build/','build/clang/') }
        $kasanFull=$DebugMemory -and !$DataRaces -and $Target -in @('virt','handoff-test')
        if ($KernelCoverage) {
            $out=$out.Replace('build/','build/kcov/')
            $common+='-DOUROS_KCOV'
        }
        if ($DebugMemory) {
            $out=$out.Replace('build/',$(if ($DataRaces) { 'build/debug-races/' } else { 'build/debug-memory/' }))
            $common+='-DOUROS_DEBUG_MEMORY'
            # Whole-kernel sanitizer (task 565) on QEMU targets: the shadow
            # sits at a fixed address above the image in qemu_virt.ld.
            if ($kasanFull) { $common+='-DOUROS_KASAN_FULL' }
            if ($DataRaces) { $common+='-DOUROS_KCSAN' }
        }
        # The diagnostic profile (default) keeps known-answer self-test
        # commands. The release profile builds into its own directory and
        # leaves the self-test fixtures out of the kernel.
        if ($KernelProfile -eq 'diagnostic') { $common+='-DOUROS_SELFTESTS' } else { $out="$out-release" }
        # Per-thread kernel stacks (kernel plan task 523). QEMU targets use them;
        # Pi images keep the per-CPU stack until a Pi 5 capture exists.
        # The whole-kernel sanitizer (task 565) shadows stacks at a fixed
        # offset from RAM, so -DebugMemory keeps the per-CPU stacks in RAM.
        if ($kasanFull -and $ThreadKernelStacks -eq 'on') {
            throw '-DebugMemory QEMU builds use per-CPU kernel stacks; drop -ThreadKernelStacks on.'
        }
        if ($ThreadKernelStacks -eq 'on' -or
            ($ThreadKernelStacks -eq 'auto' -and $Target -in @('virt','handoff-test') -and !$kasanFull)) {
            $common+='-DOUROS_THREAD_KERNEL_STACKS'
        }
        # PAC return-address signing and BTI landing pads (task 564). The kernel
        # enables them when the CPU has them (QEMU -cpu max). Pi images keep
        # the current code until a Pi 5 capture exists.
        $pacBti=$BranchProtection -eq 'on' -or
            ($BranchProtection -eq 'auto' -and $Target -in @('virt','handoff-test'))
        if ($pacBti) { $common+='-DOUROS_BRANCH_PROTECTION' }
        # Read-only after init (task 564). Pi images keep the boot-only data
        # writable until a Pi 5 capture exists.
        if ($RoAfterInit -eq 'on' -or ($RoAfterInit -eq 'auto' -and $Target -in @('virt','handoff-test'))) {
            $common+='-DOUROS_RO_AFTER_INIT'
        }
        # 16-bit ASIDs where the CPU reports them (task 541). Pi images keep
        # 8-bit ASIDs until a Pi 5 capture exists.
        if ($Asid16 -eq 'on' -or ($Asid16 -eq 'auto' -and $Target -in @('virt','handoff-test'))) {
            $common+='-DOUROS_ASID16'
        }
        # Monitor idles in WFI, tickless with UART RX IRQs (task 543). Pi images
        # keep the spinning monitor until a Pi 5 capture exists.
        if ($Tickless -eq 'on' -or ($Tickless -eq 'auto' -and $Target -in @('virt','handoff-test'))) {
            $common+='-DOUROS_TICKLESS'
        }
        # Randomized heap and kernel stack base (task 538). Pi images keep the
        # fixed slot until a Pi 5 capture exists.
        if ($Kaslr -eq 'on' -or ($Kaslr -eq 'auto' -and $Target -in @('virt','handoff-test'))) {
            $common+='-DOUROS_KASLR'
        }
        # Soft and hard lockup detection (task 585). Pi images leave it out
        # until a Pi 5 capture exists.
        if ($Lockup -eq 'on' -or ($Lockup -eq 'auto' -and $Target -in @('virt','handoff-test'))) {
            $common+='-DOUROS_LOCKUP'
        }
        # PSCI CPU_SUSPEND as a deeper idle state (task 584). Pi images keep
        # WFI until a Pi 5 capture exists.
        if ($IdleStates -eq 'on' -or ($IdleStates -eq 'auto' -and $Target -in @('virt','handoff-test'))) {
            $common+='-DOUROS_IDLE_STATES'
        }
        # Seeded fault injection (task 620): QEMU test kernels only.
        if ($FaultInject -eq 'on' -or ($FaultInject -eq 'auto' -and $Target -in @('virt','handoff-test'))) {
            $common+='-DOUROS_FAULT_INJECT'
        }
        # Console transmit ring (task 525). Pi images keep the polled PL011 path
        # until a capture shows the ring draining from the tick on the Pi 5.
        if ($ConsoleTxRing -eq 'on' -or ($ConsoleTxRing -eq 'auto' -and $Target -in @('virt','handoff-test'))) {
            $common+='-DOUROS_CONSOLE_TX_RING'
        }
        New-Item -ItemType Directory -Force -Path $out | Out-Null
        $keyFlags=@('-DOUROS_KERNEL_EXEC_VERIFY')
        if ($ExecPublicKey) {
            if ($ExecPublicKey.Count -gt 8) { throw 'At most eight execution keys are supported' }
            $rows=@(foreach ($path in $ExecPublicKey) {
                [byte[]]$key=[IO.File]::ReadAllBytes((Resolve-Path -LiteralPath $path).Path)
                if ($key.Length -eq 65 -and $key[0] -eq 4) { $key=[byte[]]$key[1..64] }
                if ($key.Length -ne 64) { throw 'Expected a raw P-256 X||Y or uncompressed SEC1 public key' }
                '{'+(($key | ForEach-Object { '0x{0:x2}' -f $_ }) -join ',')+'}'
            })
            if (@($rows | Sort-Object -Unique).Count -ne $rows.Count) { throw 'Duplicate execution key' }
            $header="static const unsigned char exec_keys[][64]={"+($rows -join ',')+"};`nenum { EXEC_KEYS="+$rows.Count+" };`n"
            $headerPath="$out/execution-keys.h"
            if (!(Test-Path -LiteralPath $headerPath) -or [IO.File]::ReadAllText((Resolve-Path -LiteralPath $headerPath).Path) -cne $header) {
                [IO.File]::WriteAllText((Join-Path $ProjectRoot $headerPath),$header,[Text.Encoding]::ASCII)
            }
            $keyFlags+=@('-DOUROS_EXEC_KEY_HEADER',"-I$out")
        }
        # Built-in package signing pins: the SHA-256 of a raw P-256 public key
        # (X||Y), as build-repository.py prints them. They cannot be removed at
        # run time, and they disable manual pkgtrust set/add.
        $anchorFlags=@()
        if ($PackageTrustPin) {
            if ($PackageTrustPin.Count -gt 4) { throw 'At most four built-in package pins are supported' }
            foreach ($pin in $PackageTrustPin) {
                if ($pin -cnotmatch '^[0-9a-f]{64}$') { throw "Package pin must be 64 lowercase hex digits: $pin" }
            }
            if (@($PackageTrustPin | Sort-Object -Unique).Count -ne $PackageTrustPin.Count) { throw 'Duplicate package pin' }
            $rows=@(foreach ($pin in $PackageTrustPin) { '{'+((0..31 | ForEach-Object { '0x'+$pin.Substring(2*$_,2) }) -join ',')+'}' })
            $header="static const unsigned char builtin_package_pins[][32]={"+($rows -join ',')+"};`nenum { BUILTIN_PACKAGE_PINS="+$rows.Count+" };`n"
            $headerPath="$out/package-anchors.h"
            if (!(Test-Path -LiteralPath $headerPath) -or [IO.File]::ReadAllText((Resolve-Path -LiteralPath $headerPath).Path) -cne $header) {
                [IO.File]::WriteAllText((Join-Path $ProjectRoot $headerPath),$header,[Text.Encoding]::ASCII)
            }
            $anchorFlags=@('-DOUROS_PACKAGE_ANCHOR_HEADER',"-I$out")
        }
        # Source and per-file flag lists live in kernel-sources.psd1, in link order.
        $lists=Import-PowerShellDataFile (Join-Path $PSScriptRoot 'kernel-sources.psd1')
        $sources=@($lists.Kernel | ForEach-Object { if ($_ -eq '{entry}') { $entrySource } elseif ($_ -eq '{board}') { $boardSource } else { $_ } })
        if ($Target -eq 'rpi5') { $sources+=$lists.StorageRpi5 }
        elseif ($Target -eq 'rpi_zero2w') { $sources+=$lists.StorageZero2w }
        else { $sources+=$lists.StorageQemu }
        $sources+=$lists.KernelTail
        if ($Target -eq 'rpi5') { $sources+=$lists.PlatformRpi5 }
        if ($Target -ne 'rpi5') { $sources+='kernel/core/fdt.c' }
        if ($KernelProfile -eq 'release') { $sources=@($sources | Where-Object { $_ -notin $lists.SelfTests }) }
        $objects = @()
        $compiled = 0
        foreach ($source in $sources) {
            $object = "$out/" + ($source -replace '[/\\.]','_') + '.o'
            # Favor smaller implementations for bounded kernel paths.
            $optimize=if ($source -in $lists.SizeOptimized -or ($Target -eq 'rpi5' -and $source -in $lists.SizeOptimizedRpi5)) {
                @('-Os')
            } else { @() }
            if ($Target -eq 'rpi5' -and $source -eq 'kernel/interrupts/exception.c') {
                $optimize=@($optimize)+@('-fno-tree-switch-conversion')
            }
            if ($source -in @('lib/sha256.c','lib/aes.c','lib/aes_gcm.c','lib/crypto_ce.c','arch/aarch64/crypto/ce.S')) {
                $optimize=@($optimize)+@('-DOUROS_CRYPTO_ACCEL','-DOUROS_KERNEL_CRYPTO')
            }
            if ($source -eq 'kernel/process/elf_app.c') { $optimize=@($optimize)+$keyFlags }
            if ($source -eq 'kernel/core/package_trust.c') { $optimize=@($optimize)+$anchorFlags }
            if ($source -eq 'lib/memory.c') { $optimize=@('-DOUROS_MEMORY_PAIRS','-fno-tree-loop-optimize') }
            if ($source -eq 'network/firewall.c') { $optimize=@($optimize)+@('-DOUROS_KERNEL_TRACE') }
            if ($Target -notin @('rpi5','rpi_zero2w') -and $source -eq 'drivers/random/pi5_rng200.c') {
                $optimize=@($optimize)+@('-DOUROS_VIRTIO_RNG')
            }
            if ($Target -notin @('rpi5','rpi_zero2w') -and $source -eq 'kernel/core/console_input.c') {
                $optimize=@($optimize)+@('-DOUROS_QEMU_INPUT')
            }
            if (!$DebugMemory -and $source.EndsWith('.c') -and $source -ne 'kernel/memory/hardening.c') {
                $optimize=@($optimize)+@('-fstack-protector-strong')
            }
            if ($DebugMemory -and $source.EndsWith('.c') -and $source -ne 'kernel/memory/hardening.c') {
                $optimize=@($optimize)+@('-fstack-protector-strong','-mstack-protector-guard=sysreg',
                    '-mstack-protector-guard-reg=tpidrro_el0','-mstack-protector-guard-offset=0')
                if ($DataRaces) {
                    # Every plain, volatile and atomic access calls the
                    # detector (kernel/memory/races.c, never instrumented).
                    if ($source -notin @('kernel/memory/heap.c','lib/memory.c','kernel/memory/races.c')) {
                        $optimize+=@('-fsanitize=thread','--param=tsan-distinguish-volatile=1',
                            '--param=tsan-instrument-func-entry-exit=0','-Wno-tsan')
                    }
                } elseif ($source -notin @('kernel/memory/heap.c','lib/memory.c')) {
                    $optimize+=@('-fsanitize=kernel-address','--param=asan-instrumentation-with-call-threshold=0')
                    if ($Target -in @('virt','handoff-test')) {
                        # Stack redzones, fake frames for use after return,
                        # and global redzones (task 565).
                        $optimize+=@('-fasan-shadow-offset=0x3a200000','--param=asan-stack=1',
                            '--param=asan-globals=1','--param=asan-use-after-return=1')
                    } else {
                        $optimize+=@('--param=asan-stack=0','--param=asan-globals=0')
                    }
                }
            }
            # Only the kernel's own code is instrumented: lib/ is shared with user
            # programs and measured by the host suites (and its crypto would run
            # several times slower). A coverage call at the start of a block
            # clobbers argument registers, so reset.c, which loads x0-x3 for PSCI
            # before a branch and its asm, stays uninstrumented.
            if ($KernelCoverage -and $source.EndsWith('.c') -and !$source.StartsWith('lib/') -and
                $source -notin @('kernel/core/kcov.c','arch/aarch64/boot/reset.c')) {
                $optimize=@($optimize)+@('-fsanitize-coverage=trace-pc')
            }
            # Keep shared CPU paths on the Armv8.0 baseline for the A53 and A76 profiles.
            $sourceCpu=if ($source -in $lists.BaselineCpu) { 'cortex-a53' } else { $cpu }
            $seed=if ($Compiler -eq 'Gcc') { @("-frandom-seed=$source") } else { @() }
            $branch=@()
            if ($pacBti -and $source.EndsWith('.c')) {
                # The sanitizer hooks run on every memory access: landing pads
                # only, no return signing (QEMU emulates each PAC in software).
                $branch=if ($source -in @('kernel/memory/hardening.c','kernel/memory/races.c','kernel/core/kcov.c')) {
                    @('-mbranch-protection=bti') } else { @('-mbranch-protection=standard') }
            }
            $arguments=$common + $optimize + $seed + $branch + @("-mcpu=$sourceCpu",'-c',$source,'-o',$object)
            if ($Rebuild -or !(Test-ObjectCurrent $object ($arguments -join ' '))) {
                Invoke-Tool gcc ($arguments + @('-MMD','-MF',"$object.d"))
                Set-Content -Encoding ASCII -NoNewline -LiteralPath "$object.cmd" -Value ($arguments -join ' ')
                ++$compiled
            }
            $objects += $object
        }
        Write-Output "Compiled $compiled of $($sources.Count) sources; the rest were current."
        $definition=@(
            '.section .rodata.crash_symbols,"a"',
            '.balign 8',
            '.global __crash_symbols,__crash_symbols_end',
            '__crash_symbols:',
            ".incbin ""$out/kernel.symbin""",
            '__crash_symbols_end:'
        )
        Set-Content -Encoding ASCII -LiteralPath "$out/crash-symbols.S" -Value $definition
        [IO.File]::WriteAllBytes((Join-Path $ProjectRoot "$out/kernel.symbin"),[byte[]]::new(8))
        $command=$linkOptions + @('--build-id=none','--no-undefined','--gc-sections','-T',$linker,"-Map=$out/kernel.map",'-o',"$out/kernel.elf") + $objects + @("$out/crash-symbols.o")
        Invoke-Tool gcc @('-c',"$out/crash-symbols.S",'-o',"$out/crash-symbols.o")
        Invoke-Tool ld $command
        Write-CompactSymbols "$out/kernel.elf" "$out/kernel.symbin"
        Invoke-Tool gcc @('-c',"$out/crash-symbols.S",'-o',"$out/crash-symbols.o")
        Invoke-Tool ld $command
        Verify-Elf $out 'kernel'
        if ($Target -in @('rpi5','handoff-test')) {
            $bytes=[IO.File]::ReadAllBytes((Join-Path $ProjectRoot "$out/kernel.bin"))
            $profile=Get-Rpi5Profile $Console
            $dtbAddress=Get-Rpi5DtbAddress (Get-Content -LiteralPath $profile.Config)
            Assert-Rpi5ImageHeader $bytes $dtbAddress
        } elseif ($Target -eq 'rpi_zero2w') {
            $bytes=[IO.File]::ReadAllBytes((Join-Path $ProjectRoot "$out/kernel.bin"))
            Assert-Rpi5ImageHeader $bytes 0x02000000
        }
        if ($Target -eq 'rpi5') {
            if (!(Test-Rpi5KernelConsole $bytes $Console -RequireMarker)) { throw 'Kernel/console profile mismatch' }
            Copy-Item -LiteralPath "$out/kernel.bin" -Destination "$out/ouros-rpi5.img"
            $span=[BitConverter]::ToUInt64($bytes,16)
            Write-Output "Pi 5 kernel span: $span bytes. Space before firmware DTB: $($dtbAddress-0x80000-$span) bytes."
            if (!$KeepBuildFiles -and $Compiler -eq 'Gcc') { & "$PSScriptRoot/clean-build.ps1" }
            Write-Output "Built Pi 5 candidate at $out/ouros-rpi5.img. $($profile.HardwareEvidence)"
        } else { Write-Output "Built $out/kernel.elf for QEMU only." }
    }
} finally { Pop-Location }
