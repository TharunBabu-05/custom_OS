[CmdletBinding()]
param([switch]$Test,[switch]$Archive,[switch]$SharedCore)
$ErrorActionPreference='Stop'
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    $clang=if ($env:OUROS_CLANG) { $env:OUROS_CLANG } else {
        Join-Path $ProjectRoot '.dist/msys-clang/clang64/bin/clang.exe'
    }
    if (!(Test-Path -LiteralPath $clang)) { $clang=(Get-Command clang -ErrorAction Stop).Source }
    if ($Archive -and $SharedCore) { throw 'The shared-core build is not a release image yet' }
    $out=if ($SharedCore) { 'build/riscv64-shared' } else { 'build/riscv64-virt' }
    New-Item -ItemType Directory -Force -Path $out | Out-Null
    . "$PSScriptRoot/reproducible.ps1"
    $commit=Get-OurOSSourceCommit $ProjectRoot
    $sourceHeader="$out/platform-source.h"
    Set-Content -LiteralPath $sourceHeader -Encoding Ascii -Value ('#define OUROS_BUILD_COMMIT "' + $commit + '"')
    $elf="$out/kernel.elf"
    $flags=@('--target=riscv64-none-elf','-march=rv64gc','-mabi=lp64','-mcmodel=medany',
        '-mno-relax','-msmall-data-limit=0','-ffreestanding','-fno-builtin','-fno-stack-protector',
        '-ffunction-sections','-fdata-sections','-O2','-Wall','-Wextra','-Werror',
        '-Iinclude','-Iuser/runtime/freestanding')
    $link=@('-nostdlib','-fuse-ld=lld',"-B$(Split-Path -Parent $clang)",'-Wl,--gc-sections,--build-id=none')
    $kernelSources=@(
        'arch/riscv64/start.S'
        'arch/riscv64/virt.c'
        'arch/riscv64/plic.c'
        'arch/riscv64/smp.c'
        'arch/riscv64/user.c'
        'arch/riscv64/user_mmu.c'
        'arch/riscv64/hypervisor.c'
        'arch/riscv64/hv_devices.c'
        'arch/riscv64/hypervisor_entry.S'
        'arch/riscv64/net.c'
        'tests/riscv64_user.c'
        'kernel/scheduler/run_queue.c'
        'kernel/core/dt_property.c'
        'kernel/core/platform_boot.c'
        'kernel/memory/pages.c'
        'kernel/memory/map.c'
        'kernel/memory/fdt_memory.c'
        'kernel/memory/heap.c'
        'filesystem/ramfs.c'
        'filesystem/fat32.c'
        'drivers/storage/partition.c'
        'filesystem/persist.c'
        'filesystem/ourfs_v7.c'
        'lib/sha256.c'
        'lib/compress.c'
        'drivers/storage/block.c'
        'drivers/storage/block_queue.c'
        'drivers/storage/virtio_blk.c'
        'drivers/virtio/virtio_mmio.c'
        'drivers/random/virtio_rng.c'
        'network/ethernet_ipv4.c'
        'network/tcp.c'
        'network/udp.c'
        'lib/crypto.c'
        'lib/memory.c'
        'kernel/process/app_args.c'
        'kernel/process/elf_app.c'
        'kernel/syscall/policy.c'
    )
    $kernelFlags=@()
    if ($SharedCore) {
        $lists=Import-PowerShellDataFile (Join-Path $PSScriptRoot 'kernel-sources.psd1')
        $kernelSources+=$lists.RiscvShared
        $kernelFlags+=@('-DOUROS_RV64_SHARED_CORE','-DOUROS_KERNEL_EXEC_VERIFY','-DOUROS_VIRTIO_RNG',
                        '-Wl,--defsym=__rv_arena_base=0x80c00000')
    } else {
        $kernelSources+=@('arch/riscv64/runtime.c','arch/riscv64/runtime_syscall.c','arch/riscv64/runtime_vfs.c')
    }
    & $clang @flags @link @kernelFlags -DOUROS_ARCH_RISCV64 -include $sourceHeader '-Wl,-T,linker/riscv64-virt.ld' @kernelSources -o $elf
    if ($LASTEXITCODE) { throw 'RV64 build failed' }
    $python=$null
    foreach ($candidate in @('python3','python')) {
        $cmd=Get-Command $candidate -ErrorAction SilentlyContinue
        if ($cmd -and $cmd.Source -notmatch 'WindowsApps') { $python=$cmd.Source; break }
    }
    if (!$python) { $python=(Get-Command python -ErrorAction Stop).Source }
    function Find-Tool([string]$BaseName,[string]$Directory) {
        foreach ($candidate in @($BaseName, "$BaseName.exe")) {
            if ($Directory) {
                $full=Join-Path $Directory $candidate
                if (Test-Path -LiteralPath $full) { return $full }
            }
        }
        $cmd=Get-Command $BaseName -ErrorAction SilentlyContinue
        if ($cmd) { return $cmd.Source }
        return (Get-Command "$BaseName.exe" -ErrorAction Stop).Source
    }
    $clangDir=Split-Path -Parent $clang
    $objcopy=Find-Tool 'llvm-objcopy' $clangDir
    $image="$out/OurOS-QEMU-RV64.img"
    & $objcopy -O binary $elf $image
    if ($LASTEXITCODE) { throw 'RV64 flat image build failed' }
    $ar=Find-Tool 'llvm-ar' $clangDir
    $objects=@()
    $libSources=@('user/runtime/call-riscv64.S','lib/memory.c','kernel/process/app_args.c',
                  'user/runtime/allocator.c','user/runtime/allocator_svc.c','user/runtime/libc.c')
    foreach ($source in (@('user/runtime/start-riscv64.S')+$libSources+@(
                          'user/runtime/native_dev.c','user/runtime/native_object.c'))) {
        $object=Join-Path $out (([IO.Path]::GetFileNameWithoutExtension($source))+'.o')
        & $clang @flags -Iuser/runtime -c $source -o $object
        if ($LASTEXITCODE) { throw "RV64 runtime build failed for $source" }
        $objects+=$object
    }
    $runtime="$out/libuos.a"
    $temporaryArchive="$out/libuos-$([guid]::NewGuid().ToString('N')).a"
    try {
        & $ar rcsD $temporaryArchive @objects
        if ($LASTEXITCODE) { throw 'RV64 libuos archive failed' }
        Move-Item -LiteralPath $temporaryArchive -Destination $runtime -Force
    } finally {
        if (Test-Path -LiteralPath $temporaryArchive) { Remove-Item -LiteralPath $temporaryArchive }
    }
    $library="$out/libuos.so"
    $pieLink='-Wl,--hash-style=sysv,-z,norelro,-T,user/runtime/user-riscv64-pie.ld'
    & $clang @flags @link -Iuser/runtime -fPIC $pieLink '-Wl,-shared,-Bsymbolic,-soname,libuos.so,-e,0,--no-undefined' `
        user/runtime/sdk-note.S @libSources -o $library
    if ($LASTEXITCODE) { throw 'RV64 libuos shared build failed' }
    $applications=@()
    foreach ($source in @('posix','posix_main','pthread','inet','dlfcn')) {
        & $clang @flags -Iuser/runtime/posix -Iuser/runtime -c "user/runtime/$source.c" -o "$out/$source.o"
        if ($LASTEXITCODE) { throw "RV64 POSIX $source build failed" }
    }
    & $ar rcsD "$out/libposix.a" "$out/posix.o" "$out/posix_main.o" "$out/pthread.o" "$out/inet.o" "$out/dlfcn.o"
    if ($LASTEXITCODE) { throw 'RV64 POSIX archive failed' }
    foreach ($app in @('shell','hello','badptr','forkchk','spin','echo','cat','wc','portdiag','grep','head','tail','cut','sort','uniq','tr','cmp','hexdump','forth','sysfuzz')) {
        $exe=Join-Path $out ($app.ToUpperInvariant()+'.ELF')
        & $clang @flags @link -Iuser/runtime '-Wl,-T,user/runtime/user-riscv64.ld,-u,_start' "user/applications/$app.c" user/runtime/text_io.c $runtime -o $exe
        if ($LASTEXITCODE) { throw "RV64 $app build failed" }
        $applications+=$exe
    }
    $smpCheck="$out/RVSMP.ELF"
    & $clang @flags @link -Iuser/runtime '-Wl,-T,user/runtime/user-riscv64.ld,-u,_start' tests/riscv64_smp.c $runtime -o $smpCheck
    if ($LASTEXITCODE) { throw 'RV64 SMP fixture build failed' }
    $applications+=$smpCheck
    $fixtureFlags=@()
    if ($SharedCore) { $fixtureFlags+='-DOUROS_RV64_SHARED_CORE' }
    $v7Check="$out/RVV7.ELF"
    & $clang @flags @link @fixtureFlags -Iuser/runtime '-Wl,-T,user/runtime/user-riscv64.ld,-u,_start' tests/riscv64_storage.c $runtime -o $v7Check
    if ($LASTEXITCODE) { throw 'RV64 v7 fixture build failed' }
    $applications+=$v7Check
    $mapCheck="$out/RVMAP.ELF"
    & $clang @flags @link @fixtureFlags -Iuser/runtime '-Wl,-T,user/runtime/user-riscv64.ld,-u,_start' tests/riscv64_mapping.c $runtime -o $mapCheck
    if ($LASTEXITCODE) { throw 'RV64 mapping fixture build failed' }
    $applications+=$mapCheck
    $mixedPoll="$out/MIXPOLL.ELF"
    & $clang @flags @link -Iuser/runtime '-Wl,-T,user/runtime/user-riscv64.ld,-u,_start' tests/mixed_poll.c $runtime -o $mixedPoll
    if ($LASTEXITCODE) { throw 'RV64 mixed poll fixture build failed' }
    $applications+=$mixedPoll
    $policyCheck="$out/POLICY.ELF"
    & $clang @flags @link -Iuser/runtime '-Wl,-T,user/runtime/user-riscv64.ld,-u,_start' tests/policy_check.c $runtime -o $policyCheck
    if ($LASTEXITCODE) { throw 'RV64 policy fixture build failed' }
    $applications+=$policyCheck
    foreach ($name in @('RVPIE','RVBADPIE')) {
        $exe=Join-Path $out "$name.ELF"
        $pieFlags=@()
        if ($name -eq 'RVBADPIE') { $pieFlags+= '-DOUROS_BAD_PIE' }
        & $clang @flags @link @pieFlags '-Wl,-pie,--no-dynamic-linker,-z,norelro,-T,user/runtime/user-riscv64-pie.ld' `
            tests/riscv64_pie.S -o $exe
        if ($LASTEXITCODE) { throw "RV64 $name fixture build failed" }
        $applications+=$exe
    }
    foreach ($side in @('a','b')) {
        $exe="$out/RVLIB$($side.ToUpperInvariant()).ELF"
        & $clang @flags @link -Iuser/runtime -fPIE $pieLink '-Wl,-pie,--no-dynamic-linker,-Bdynamic' "-DRVLIB_$side" `
            user/runtime/start-riscv64.S tests/riscv64_library.c $library -o $exe
        if ($LASTEXITCODE) { throw "RV64 shared-library client $side build failed" }
        $applications+=$exe
    }
    foreach ($app in @('httpget','tcpsrv')) {
        $exe=Join-Path $out ($app.ToUpperInvariant()+'.ELF')
        & $clang @flags @link -Iuser/runtime '-Wl,-T,user/runtime/user-riscv64.ld,-u,_start' `
            "user/applications/$app.c" user/runtime/tcp_io.c user/runtime/udp_io.c user/runtime/text_io.c user/runtime/http_net.c user/runtime/tls_net.c `
            network/dns.c network/ipv6.c `
            lib/http1.c lib/http2.c lib/tls13_client.c lib/tls13_auth.c lib/tls13_keys.c lib/pinned_cert.c lib/ecdsa.c lib/p256.c `
            lib/trust_time.c lib/aes.c lib/aes_gcm.c lib/chacha_aead.c lib/sha256.c lib/crypto.c lib/rsa_verify.c lib/sha384.c lib/sigverify.c lib/x25519.c $runtime -o $exe
        if ($LASTEXITCODE) { throw "RV64 $app build failed" }
        $applications+=$exe
    }
    $wasmNumeric="$out/wasm_numeric.o"
    & $clang @flags -Iuser/runtime -c user/runtime/wasm_numeric.c -o $wasmNumeric
    if ($LASTEXITCODE) { throw 'RV64 wasm_numeric build failed' }
    $uwasm="$out/UWASM.ELF"
    & $clang @flags @link -Iuser/runtime '-Wl,-T,user/runtime/user-riscv64.ld,-u,_start' user/applications/uwasm.c user/runtime/tcp_io.c user/runtime/wasi_host.c $wasmNumeric $runtime -o $uwasm
    if ($LASTEXITCODE) { throw 'RV64 uwasm build failed' }
    $applications+=$uwasm
    $jitWx="$out/JITWX.ELF"
    & $clang @flags @link -Iuser/runtime '-Wl,-T,user/runtime/user-riscv64.ld,-u,_start' tests/jit_wx.c $runtime -o $jitWx
    if ($LASTEXITCODE) { throw 'RV64 jit_wx build failed' }
    $applications+=$jitWx
    $wasmDir="$out/wasm"
    & $python scripts/wasm_fixtures.py $wasmDir
    if ($LASTEXITCODE) { throw 'RV64 wasm fixture generation failed' }
    foreach ($name in @('QTESTJIT.BIN','QTESTJOP.BIN','QTESTWLP.BIN','QTESTWNM.BIN','QTESTWOB.BIN','QTESTWNF.BIN','QTESTWIO.BIN','QTESTIN.BIN')) {
        $applications+="$wasmDir/$name"
    }
    $udpCheck="$out/RVUDP.ELF"
    & $clang @flags @link -Iuser/runtime '-Wl,-T,user/runtime/user-riscv64.ld,-u,_start' tests/riscv64_udp.c $runtime -o $udpCheck
    if ($LASTEXITCODE) { throw 'RV64 UDP fixture build failed' }
    $applications+=$udpCheck
    $tcpCheck="$out/RVTCP.ELF"
    & $clang @flags @link -Iuser/runtime '-Wl,-T,user/runtime/user-riscv64.ld,-u,_start' tests/riscv64_tcp.c user/runtime/tcp_io.c $runtime -o $tcpCheck
    if ($LASTEXITCODE) { throw 'RV64 TCP fixture build failed' }
    $applications+=$tcpCheck
    $hvGuestElf="$out/RVGUEST.ELF"
    $hvGuest="$out/RVGUEST.BIN"
    & $clang @flags @link '-Wl,-T,tests/riscv64_hv_guest.ld,-u,_start' tests/riscv64_hv_guest_start.S tests/riscv64_hv_guest.c -o $hvGuestElf
    if ($LASTEXITCODE) { throw 'RV64 HV guest build failed' }
    & $objcopy -O binary $hvGuestElf $hvGuest
    if ($LASTEXITCODE) { throw 'RV64 HV guest flat image build failed' }
    $applications+=$hvGuest
    $hvApp="$out/RVHV.ELF"
    & $clang @flags @link -Iuser/runtime '-Wl,-T,user/runtime/user-riscv64.ld,-u,_start' tests/riscv64_hv.c $runtime -o $hvApp
    if ($LASTEXITCODE) { throw 'RV64 HV host tool build failed' }
    $applications+=$hvApp
    $disk="$out/OurOS-QEMU-RV64-root.img"
    . "$PSScriptRoot/data-format.ps1"
    $data="$out/data-v5.bin"
    [IO.File]::WriteAllBytes((Join-Path $ProjectRoot $data),(New-OurOSDataPartition -Version 5))
    & $python scripts/image-riscv64.py $disk $data @applications --library $library
    if ($LASTEXITCODE) { throw 'RV64 FAT32 boot disk build failed' }
    if ($Test -and $SharedCore) {
        & $python scripts/test-cross-arch.py --riscv-shared $out --report "$out/cross-arch.md"
        if ($LASTEXITCODE) { throw 'RV64 shared-core matrix failed' }
        $qemuDir=if ($QemuExe) { Split-Path -Parent $QemuExe } else { '' }
        $qemu=Find-Tool 'qemu-system-riscv64' $qemuDir
        & $python scripts/test-riscv64-network.py $qemu $image $out --shared-ipv4
        if ($LASTEXITCODE) { throw 'RV64 shared-core IPv4 checks failed' }
        & $python scripts/test-riscv64-runtime.py $qemu $image $disk --host-compiler $clang --shared
        if ($LASTEXITCODE) { throw 'RV64 shared-core runtime checks failed' }
    } elseif ($Test) {
        $qemuDir=if ($QemuExe) { Split-Path -Parent $QemuExe } else { '' }
        $qemu=Find-Tool 'qemu-system-riscv64' $qemuDir
        $testDisk="$out/rv64-persistence-test.img"
        Copy-Item -LiteralPath $disk -Destination $testDisk -Force
        try {
            & $python scripts/test-riscv64.py $qemu $elf $testDisk write
            if ($LASTEXITCODE) { throw 'RV64 ELF guest checks failed' }
            & $python scripts/test-riscv64.py $qemu $image $testDisk reopen
            if ($LASTEXITCODE) { throw 'RV64 flat image guest checks failed' }
            & $python scripts/test-riscv64.py $qemu $image $testDisk reopen 1
            if ($LASTEXITCODE) { throw 'RV64 single-hart checks failed' }
        } finally { Remove-Item -LiteralPath $testDisk -ErrorAction SilentlyContinue }
        & $python scripts/test-riscv64-runtime.py $qemu $image $disk --host-compiler $clang
        if ($LASTEXITCODE) { throw 'RV64 library rejection or v7 replay checks failed' }
    }
    Write-Output "Built $elf"
    if ($Archive) {
        $zip='image_files/OurOS-QEMU-RV64.zip'
        & $python scripts/image-riscv64.py --archive $zip $elf $image $disk
        if ($LASTEXITCODE) { throw 'RV64 boot ZIP verification failed' }
        Remove-Item -LiteralPath $image,$disk
    } else {
        Write-Output "Built $image"
        Write-Output "Built $disk"
    }
} finally { Pop-Location }
