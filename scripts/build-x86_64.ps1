[CmdletBinding()]
param([switch]$Test,[switch]$Archive,[switch]$TestIntel,[switch]$SharedCore)
$ErrorActionPreference='Stop'
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    $clang=if ($env:OUROS_CLANG) { $env:OUROS_CLANG } elseif ($ToolSuffix) { '.dist/msys-clang/clang64/bin/clang.exe' }
           else { (Get-Command clang -ErrorAction Stop).Source }
    $clang=(Resolve-Path -LiteralPath $clang).Path
    $bin=Split-Path -Parent $clang
    $copy=Join-Path $bin "llvm-objcopy$ToolSuffix"
    $ar=Join-Path $bin "llvm-ar$ToolSuffix"
    if (!(Test-Path -LiteralPath $copy)) { $copy=(Get-Command llvm-objcopy -ErrorAction Stop).Source }
    if (!(Test-Path -LiteralPath $ar)) { $ar=(Get-Command llvm-ar -ErrorAction Stop).Source }
    $out=if ($SharedCore) { 'build/x86_64-shared' } else { 'build/x86_64-virt' }
    if ($SharedCore -and ($TestIntel -or $Archive)) {
        throw 'The shared x86_64 runtime build supports the QEMU smoke test only.'
    }
    New-Item -ItemType Directory -Force -Path $out | Out-Null
    . "$PSScriptRoot/reproducible.ps1"
    $commit=Get-OurOSSourceCommit $ProjectRoot
    $sourceHeader="$out/platform-source.h"
    Set-Content -LiteralPath $sourceHeader -Encoding Ascii -Value ('#define OUROS_BUILD_COMMIT "' + $commit + '"')
    $flags=@('--target=x86_64-none-elf','-ffreestanding','-fno-builtin','-fno-pic','-fno-pie','-ffunction-sections','-fdata-sections',
        '-fno-stack-protector','-mno-red-zone','-mgeneral-regs-only','-O2','-Iinclude','-Iuser/runtime',
        '-Iuser/runtime/freestanding','-Wall','-Wextra','-Werror')
    $link=@('-nostdlib','-fuse-ld=lld',"-B$bin",'-Wl,--build-id=none,--gc-sections')
    function Native([string]$Tool,[string[]]$Arguments) {
        & $Tool @Arguments
        if ($LASTEXITCODE) { throw "$Tool failed with exit code $LASTEXITCODE" }
    }
    $fpFlags=@($flags | Where-Object { $_ -ne '-mgeneral-regs-only' })
    Native $clang ($flags+@('-c','user/runtime/start-x86_64.S','-o',"$out/start.o"))
    foreach ($source in @('lib/memory.c','kernel/process/app_args.c','user/runtime/allocator.c','user/runtime/allocator_svc.c',
                          'user/runtime/native_dev.c','user/runtime/native_object.c')) {
        $objName=([IO.Path]::GetFileNameWithoutExtension($source))+'.o'
        Native $clang ($flags+@('-mcmodel=large','-c',$source,'-o',"$out/$objName"))
    }
    Native $clang ($fpFlags+@('-mcmodel=large','-c','user/runtime/libc.c','-o',"$out/libc.o"))
    Native $clang ($fpFlags+@('-mcmodel=large','-c','user/runtime/wasm_numeric.c','-o',"$out/wasm_numeric.o"))
    $runtime="$out/libuos.a"
    $temporaryArchive="$out/libuos-$([guid]::NewGuid().ToString('N')).a"
    try {
        Native $ar @('rcsD',$temporaryArchive,"$out/start.o","$out/memory.o","$out/app_args.o","$out/allocator.o",
            "$out/allocator_svc.o","$out/libc.o","$out/native_dev.o","$out/native_object.o")
        Move-Item -LiteralPath $temporaryArchive -Destination $runtime -Force
    } finally {
        if (Test-Path -LiteralPath $temporaryArchive) { Remove-Item -LiteralPath $temporaryArchive }
    }
    $pieLink=@('-Wl,--hash-style=sysv,-z,norelro,-T,linker/x86_64-user-pie.ld,-z,max-page-size=4096')
    Native $clang ($fpFlags+$link+$pieLink+@('-fPIC','-DOUROS_SHARED_RUNTIME',
        '-Wl,-shared,-Bdynamic,-Bsymbolic,-soname,libuos.so,-e,0,--no-undefined','user/runtime/start-x86_64.S',
        'lib/memory.c','kernel/process/app_args.c','user/runtime/allocator.c','user/runtime/allocator_svc.c',
        'user/runtime/libc.c','-o',"$out/libuos.so"))
    $applications=@()
    foreach ($source in @('posix','posix_main','pthread','inet','dlfcn')) {
        Native $clang ($flags+@('-mcmodel=large','-Iuser/runtime/posix','-c',"user/runtime/$source.c",'-o',"$out/$source.o"))
    }
    Native $ar @('rcsD',"$out/libposix.a","$out/posix.o","$out/posix_main.o","$out/pthread.o","$out/inet.o","$out/dlfcn.o")
    foreach ($app in @('hello','shell','badptr','forkchk','spin','echo','cat','portdiag','grep','wc','head','tail','cut','sort','uniq','tr','cmp','hexdump','forth','sysfuzz')) {
        $exe=Join-Path $out ($app.ToUpperInvariant()+'.ELF')
        # grep uses the POSIX regular expression engine (task 631); sort and uniq their key engine (task 695).
        $extra=@(if ($app -eq 'grep') { '-Iuser/runtime/posix','user/runtime/regex.c' } elseif ($app -in 'sort','uniq') { 'user/runtime/sortkey.c' })
        Native $clang ($flags+$link+@('-mcmodel=large','-Wl,-T,linker/x86_64-user.ld,-z,max-page-size=4096',
            "user/applications/$app.c",'user/runtime/text_io.c')+$extra+@("$out/libuos.a",'-o',$exe))
        $applications+=$exe
    }
    $uwasm=Join-Path $out 'UWASM.ELF'
    Native $clang ($fpFlags+$link+@('-mcmodel=large','-Wl,-T,linker/x86_64-user.ld,-z,max-page-size=4096',
        'user/applications/uwasm.c','user/runtime/tcp_io.c','user/runtime/wasi_host.c',"$out/wasm_numeric.o","$out/libuos.a",'-o',$uwasm))
    $applications+=$uwasm
    foreach ($fixture in @(@('X86SMP.ELF','tests/x86_64_smp.c'),@('X86NET.ELF','tests/x86_64_net.c'),
                           @('X86PIPE.ELF','tests/x86_64_pipe.c'),@('JITWX.ELF','tests/jit_wx.c'),
                           @('MIXPOLL.ELF','tests/mixed_poll.c'),@('POLICY.ELF','tests/policy_check.c'))) {
        $exe=Join-Path $out $fixture[0]
        Native $clang ($flags+$link+@('-mcmodel=large','-Wl,-T,linker/x86_64-user.ld,-z,max-page-size=4096',
            $fixture[1],"$out/libuos.a",'-o',$exe))
        $applications+=$exe
    }
    $leaf="$out/XLEAF1.SO"
    $wrap="$out/XWRAP1.SO"
    $libraryApp="$out/XLIB.ELF"
    Native $clang ($flags+$link+$pieLink+@('-fPIC','-DLEAF','-Wl,-shared,-Bdynamic,-soname,xleaf1.so,-e,0','tests/x86_64_library.c','user/runtime/sdk-note.S','-o',$leaf))
    Native $clang ($flags+$link+$pieLink+@('-fPIC','-DWRAP','-Wl,-shared,-Bdynamic,-soname,xwrap1.so,-e,0','tests/x86_64_library.c','user/runtime/sdk-note.S',$leaf,'-o',$wrap))
    Native $clang ($flags+$link+$pieLink+@('-fPIE','-Wl,-pie,-Bdynamic,--no-dynamic-linker,--allow-shlib-undefined','tests/x86_64_library.c',"$out/start.o",$wrap,'-o',$libraryApp))
    $applications+=$libraryApp
    $wasmDir=Join-Path $out 'wasm'
    Native 'python' @('scripts/wasm_fixtures.py',$wasmDir)
    foreach ($name in @('QTESTJIT.BIN','QTESTJOP.BIN','QTESTWLP.BIN','QTESTWNM.BIN','QTESTWOB.BIN','QTESTWNF.BIN','QTESTWIO.BIN','QTESTIN.BIN')) {
        $applications+=(Join-Path $wasmDir $name)
    }
    $kernelSources=@('arch/x86_64/boot.S','arch/x86_64/virt.c','arch/x86_64/process.c','arch/x86_64/syscall.c','arch/x86_64/irq.c','arch/x86_64/smp.c','arch/x86_64/console.c',
        'arch/x86_64/user_mmu.c','arch/x86_64/user_entry.c','kernel/core/platform_boot.c','kernel/memory/pages.c','kernel/memory/map.c','kernel/memory/heap.c','filesystem/ramfs.c',
        'drivers/display/simple_framebuffer.c','drivers/display/framebuffer_terminal.c','arch/x86_64/usb_keyboard.c',
        'drivers/usb/xhci_test.c','drivers/usb/xhci_observe.c','drivers/usb/xhci_enumerate.c','drivers/usb/usb_descriptors.c','drivers/storage/usb_bot.c','drivers/audio/media_audio.c',
        'lib/memory.c','kernel/process/app_args.c','kernel/process/elf_app.c','kernel/process/byte_pipe.c','kernel/syscall/policy.c','kernel/scheduler/edf.c','kernel/scheduler/run_queue.c',
          'filesystem/fat32.c','drivers/storage/partition.c','drivers/storage/block.c','arch/x86_64/virtio_pci.c','arch/x86_64/e1000.c',
        'arch/x86_64/pc_storage.c','drivers/storage/nvme_core.c','kernel/memory/acpi.c','drivers/input/ps2_keyboard.c',
        'network/ethernet_ipv4.c','network/udp.c','network/tcp.c','lib/crypto.c','filesystem/persist.c','filesystem/ourfs_v7.c','lib/sha256.c','lib/compress.c',
        'drivers/storage/block_queue.c')
    $kernelFlags=@('-DOUROS_ARCH_X86_64','-include',$sourceHeader,'-Wl,-T,linker/x86_64-virt.ld')
    if ($SharedCore) {
        $lists=Import-PowerShellDataFile (Join-Path $PSScriptRoot 'kernel-sources.psd1')
        $exclude=@('arch/riscv64/shared.c','drivers/virtio/virtio_balloon.c')
        $kernelSources+=@($lists.RiscvShared | Where-Object { $_ -notin $exclude })
        $kernelSources+=$lists.X86Shared
        $kernelFlags+=@('-DOUROS_X86_SHARED_CORE','-DOUROS_KERNEL_EXEC_VERIFY')
    }
    $kernelSources=@($kernelSources | Select-Object -Unique)
    Native $clang ($flags+$link+$kernelFlags+$kernelSources+@('-o',"$out/kernel.elf"))
    Native $copy @('-O','binary',"$out/kernel.elf","$out/OurOS-QEMU-x86_64.img")
    $nm=Join-Path $bin "llvm-nm$ToolSuffix"
    if (!(Test-Path -LiteralPath $nm)) { $nm=(Get-Command llvm-nm -ErrorAction Stop).Source }
    $symbols=& $nm "$out/kernel.elf"
    if ($LASTEXITCODE) { throw 'Cannot read x86 kernel handoff symbols' }
    $entry=[regex]::Match(($symbols -join "`n"),'(?m)^([0-9a-f]+) T x86_efi_entry\s*$').Groups[1].Value
    $end=[regex]::Match(($symbols -join "`n"),'(?m)^([0-9a-f]+) B x86_memory_end\s*$').Groups[1].Value
    if (!$entry -or !$end) { throw 'Missing x86 UEFI handoff symbols' }
    $efiFlags=@('--target=x86_64-pc-windows-msvc','-ffreestanding','-fno-builtin','-fno-stack-protector',
        '-mno-red-zone','-mgeneral-regs-only','-Os','-Wall','-Wextra','-Werror','-Iinclude','-Iuser/runtime/freestanding')
    Native $clang ($efiFlags+@("-DX86_EFI_ENTRY=0x$entry","-DX86_MEMORY_END=0x$end",
        '-c','arch/x86_64/uefi.c','-o',"$out/uefi.obj"))
    Native $clang ($efiFlags+@('-c','arch/x86_64/uefi_payload.S','-o',"$out/uefi_payload.obj"))
    Native $clang ($efiFlags+@('-c','kernel/memory/acpi.c','-o',"$out/efi-acpi.obj"))
    Native $clang ($efiFlags+@('-c','lib/uefi_loader.c','-o',"$out/efi-loader.obj"))
    Native $clang ($efiFlags+@('-c','lib/memory.c','-o',"$out/efi-memory.obj"))
    $efi="$out/BOOTX64.EFI"
    $efiLink=Join-Path $bin "lld-link$ToolSuffix"
    if (!(Test-Path -LiteralPath $efiLink)) { $efiLink=(Get-Command lld-link -ErrorAction Stop).Source }
    Native $efiLink @('/nologo','/nodefaultlib','/machine:x64','/subsystem:efi_application','/timestamp:0',
        '/entry:efi_main','/base:0x400000',"/out:$efi","$out/uefi.obj","$out/uefi_payload.obj",
        "$out/efi-acpi.obj","$out/efi-loader.obj","$out/efi-memory.obj")
    . "$PSScriptRoot/data-format.ps1"
    $data="$out/data-v5.bin"
    [IO.File]::WriteAllBytes((Join-Path $ProjectRoot $data),(New-OurOSDataPartition -Version 5))
    $parameters=@("$out/OurOS-QEMU-x86_64.img",$data)+$applications+@('--efi',$efi,'--library',$leaf,'--library',$wrap,
        '--library',"$out/libuos.so")
    if ($Test -and !$SharedCore) { $parameters+='--test' }
    if ($TestIntel) { $parameters+='--test-intel' }
    if ($Archive) { $parameters+=@('--archive','image_files/OurOS-QEMU-x86_64.zip') }
    Native python (@('scripts/test-x86_64.py')+$parameters)
    if ($SharedCore -and $Test) {
        Native python @('scripts/test-x86-shared.py',$out)
    }
} finally { Pop-Location }
