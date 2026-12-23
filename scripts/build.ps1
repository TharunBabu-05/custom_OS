[CmdletBinding()]
param([ValidateSet('check','virt','rpi5','rpi_zero2w','handoff-test')][string]$Target = 'check',
      [ValidateSet('debug','header')][string]$Console = 'debug',[switch]$KeepBuildFiles,[switch]$Rebuild,
      [ValidateSet('Gcc','Clang')][string]$Compiler='Gcc',[string]$ClangDirectory,
      [switch]$DebugMemory,[string[]]$ExecPublicKey,[string[]]$PackageTrustPin,
      [ValidateSet('diagnostic','release')][string]$KernelProfile='diagnostic')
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
        if ($DebugMemory) {
            $out=$out.Replace('build/','build/debug-memory/')
            $common+='-DOUROS_DEBUG_MEMORY'
        }
        # The diagnostic profile (default) keeps known-answer self-test
        # commands. The release profile builds into its own directory and
        # leaves the self-test fixtures out of the kernel.
        if ($KernelProfile -eq 'diagnostic') { $common+='-DOUROS_SELFTESTS' } else { $out="$out-release" }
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
        $sources = @($entrySource,'arch/aarch64/interrupts/vectors.S','arch/aarch64/interrupts/test_context.S','arch/aarch64/interrupts/test_irq_context.S','arch/aarch64/interrupts/irq.c','kernel/interrupts/exception.c','kernel/interrupts/tick.c','kernel/interrupts/irq_work.c','drivers/irq/gic.c','drivers/irq/gic_dt.c','drivers/irq/bcm2836_irq.c','drivers/irq/irq_probe.c','arch/aarch64/mmu/control.S','arch/aarch64/mmu/runtime.c','kernel/memory/mmu_tables.c',
            $boardSource,'drivers/uart/pl011.c','drivers/timer/arch_timer.c','arch/aarch64/context/switch.S','arch/aarch64/context/fpsimd.S','arch/aarch64/context/test_switch.S','kernel/scheduler/policy.c','kernel/scheduler/tasks.c','kernel/scheduler/smp_lock.c','kernel/scheduler/deadline_queue.c','kernel/scheduler/run_queue.c','kernel/scheduler/cpu_idle.c','kernel/scheduler/edf.c','kernel/scheduler/futex_queue.c',
            'kernel/core/console.c','kernel/core/terminal.c','kernel/core/console_input.c','kernel/core/main.c','kernel/core/platform_boot.c','kernel/core/trust_time_commands.c','kernel/core/reboot.c','kernel/scheduler/network_worker.c','arch/aarch64/boot/reset.c','drivers/reset/reset_dt.c','lib/memory.c',
            'arch/aarch64/boot/cpu_commands.c','arch/aarch64/cpu/speculation.c','kernel/core/cpu_topology.c','arch/aarch64/boot/secondary.S','arch/aarch64/boot/smp.c','kernel/memory/smp_memory.c',
            'kernel/memory/map.c','kernel/memory/fdt_memory.c','kernel/memory/pages.c',
            'kernel/memory/boot_memory.c','kernel/memory/heap.c','kernel/memory/page_commands.c','kernel/memory/heap_commands.c','filesystem/ramfs.c','kernel/core/fs_commands.c',
            'drivers/storage/block.c','filesystem/fat32.c','drivers/storage/partition.c','filesystem/iso9660.c','kernel/core/iso_commands.c','filesystem/foreign_fs.c','kernel/core/foreign_commands.c','filesystem/persist.c','filesystem/data_extents.c','filesystem/ourfs_v7.c','filesystem/vfs.c','filesystem/fuse.c','filesystem/namespace.c','filesystem/kfile.c','kernel/core/file_commands.c','kernel/core/storage_commands.c','kernel/core/storage_cut.c','lib/compress.c',
            'kernel/process/app_args.c','kernel/process/app_env.c','kernel/process/app_profile.c','kernel/process/elf_app.c','kernel/process/user_mmu.c','kernel/process/user_heap.c','kernel/process/byte_pipe.c','kernel/process/process_events.c','kernel/process/user_timers.c','kernel/process/page_budget.c','kernel/process/process.c','kernel/core/process_commands.c','kernel/core/app_files.c','arch/aarch64/context/user.S',
            'kernel/core/dt_property.c','drivers/usb/xhci_observe.c','drivers/usb/pi5_usb_dt.c',
            'kernel/core/usb_commands.c','drivers/usb/xhci_test.c','drivers/usb/xhci_test_report.c',
            'drivers/usb/xhci_enumerate.c','drivers/usb/usb_descriptors.c','drivers/storage/usb_bot.c',
            'drivers/storage/brcm_firmware.c','drivers/storage/brcm_start.c','drivers/storage/brcm_control.c','drivers/storage/brcm_prepare.c','drivers/storage/brcm_scan.c','drivers/storage/brcm_auth.c','drivers/storage/brcm_auth_probe.c','drivers/storage/brcm_join_probe.c','drivers/storage/brcm_sae_probe.c','drivers/storage/brcm_assoc.c','drivers/storage/brcm_keys.c','drivers/storage/wifi_target.c','lib/sha256.c','lib/crypto.c','lib/trust_time.c','lib/aes.c','lib/aes_selftest.c','lib/wpa_rsn.c','lib/wpa_keys.c','lib/wpa_probe.c','lib/wpa_group_rekey.c','network/dhcp.c','network/netprobe.c','network/udp.c','network/tcp.c','network/local_socket.c','network/firewall.c','network/dns.c','network/dns_selftest.c','network/session.c','network/netprobe_selftest.c','network/dhcp_selftest.c','lib/wpa_retry_selftest.c','lib/wpa_kde.c','lib/wpa_kde_selftest.c','lib/wpa_keys_selftest.c','lib/p256.c','lib/p256_selftest.c','lib/sae_h2e.c','lib/sae_hunt.c','lib/sae_h2e_selftest.c','lib/sae_session.c','lib/sae_session_selftest.c','drivers/random/rng200.c','drivers/random/pi5_rng200.c','kernel/core/wifi_files.c')
        $sources+=@('kernel/process/lifecycle.c','kernel/process/image.c','kernel/process/services.c','kernel/process/vm.c','kernel/process/kernel_latency.c','kernel/process/ipc.c','kernel/process/signal.c',
            'kernel/process/sched_broker.c','kernel/process/terminal.c','kernel/process/fd.c','kernel/process/fd_local.c','kernel/process/fd_poll.c','kernel/process/io_ring.c',
            'kernel/syscall/dispatch.c','kernel/syscall/policy.c','kernel/syscall/file.c','kernel/syscall/process.c','kernel/syscall/vm.c',
            'kernel/syscall/ipc.c','kernel/syscall/net.c','kernel/syscall/security.c','kernel/syscall/release.c')
        $sources+=@('kernel/core/package.c','kernel/core/package_catalog.c','kernel/core/package_trust.c','kernel/core/installer.c','kernel/core/trust_bundle.c','lib/ecdsa.c','lib/pinned_cert.c','lib/rsa_verify.c','network/sntp.c','network/ip_route.c','kernel/core/sntp_command.c','kernel/core/firewall_config.c','kernel/core/crash.c',
            'kernel/core/accounts.c','kernel/core/attest.c','kernel/core/keyring.c','kernel/core/security_audit.c','kernel/core/maintenance.c','lib/crypto_ce.c','arch/aarch64/crypto/ce.S','lib/password.c','kernel/core/flight.c','lib/probe_vm.c','network/packet_capture.c')
        $sources+=@('arch/aarch64/mmu/heap_vm.c','kernel/process/user_vm.c','kernel/memory/page_swap.c',
            'drivers/storage/storage_crypt.c')
        $sources+='kernel/memory/hardening.c'
        if ($Target -eq 'rpi5') { $sources+=@('drivers/storage/sdhci.c','drivers/storage/sdio.c','drivers/storage/brcm_sdio.c','drivers/storage/brcm_chip.c','drivers/storage/pi5_sd.c','drivers/storage/pi5_sd_probe.c','drivers/storage/pi5_wifi_probe.c','drivers/storage/pi5_wifi_power.c','drivers/usb/pi5_dma.c','drivers/usb/pi5_xhci_test.c') }
        elseif ($Target -eq 'rpi_zero2w') { $sources+=@('drivers/storage/sdhci.c','drivers/storage/sdio.c','drivers/storage/bcm283x_sd.c') }
        else { $sources+=@('drivers/storage/virtio_blk.c','drivers/net/virtio_net.c','drivers/virtio/virtio_mmio.c','drivers/virtio/virtio_balloon.c','drivers/random/virtio_rng.c','drivers/random/virtio_pci_rng.c','network/ethernet_ipv4.c','network/ipv6.c',
            'network/link_udp.c','network/mdns.c','network/dhcp6.c','network/tunnel.c','network/hv_nat.c',
            'arch/aarch64/boot/ourhv.S','kernel/core/ourhv.c','kernel/core/ourhv_memory.c','kernel/core/ourhv_devices.c','kernel/core/ourhv_fdt.c',
            'drivers/storage/virtio_9p.c','filesystem/ninep.c',
            'drivers/usb/qemu_xhci_test.c','drivers/display/qemu_ramfb.c','drivers/display/virtio_gpu.c','drivers/platform/qemu_pci.c','drivers/pci/ecam.c','drivers/iommu/smmuv3.c','drivers/storage/qemu_nvme.c','drivers/storage/sdhci.c','drivers/storage/qemu_sdhci.c','drivers/storage/md_block.c','drivers/storage/qemu_md.c',
            'drivers/input/virtio_input.c','drivers/audio/qemu_hda.c',
            'user/runtime/wave_mix.c','drivers/uart/qemu_debug_rsp.c','arch/aarch64/interrupts/debug_memory.c',
            'tests/udp_worker.c') }
        $sources+=@('drivers/audio/media_audio.c','drivers/display/media_frame.c')
        $sources+=@('drivers/display/simple_framebuffer.c','drivers/display/framebuffer_terminal.c','kernel/core/framebuffer_commands.c')
        $sources+=@('drivers/display/qemu_desktop.c','drivers/display/desktop_control.c',
            'drivers/display/desktop_clipboard.c','lib/ui.c','lib/vector_path.c')
        $sources+=@('drivers/platform/pi5_health.c','drivers/platform/pi5_mailbox.c','kernel/core/platform_health_commands.c')
        $sources+=@('kernel/core/dt_resources.c','kernel/core/device_inventory.c')
        $sources+=@('kernel/core/resources.c','kernel/core/resource_report.c','kernel/core/device_binding.c','drivers/platform/dma_mapping.c')
        $sources+=@('kernel/core/rp1_commands.c','kernel/core/rp1_dma_command.c','kernel/core/pcie_commands.c')
        $sources+=@('drivers/gpio/pl061.c','drivers/gpio/rp1_bus.c','drivers/reset/watchdog.c','drivers/uart/bt_hci.c','drivers/storage/nvme_core.c')
        if ($Target -eq 'rpi5') { $sources+=@('drivers/platform/rp1_probe.c','drivers/platform/rp1_dma_test.c','drivers/platform/rp1_msix.c','drivers/platform/rp1_eth.c','drivers/platform/rp1_eth_loop.c','network/ethernet_ipv4.c','network/ipv6.c','network/link_udp.c','network/dhcp6.c','drivers/platform/pi5_pcie.c') }
        if ($Target -ne 'rpi5') { $sources+='kernel/core/fdt.c' }
        if ($KernelProfile -eq 'release') {
            $selftests=@('lib/aes_selftest.c','lib/p256_selftest.c','lib/sae_session_selftest.c','lib/sae_h2e_selftest.c',
                'lib/wpa_retry_selftest.c','lib/wpa_keys_selftest.c','lib/wpa_kde_selftest.c','network/dns_selftest.c',
                'network/dhcp_selftest.c','network/netprobe_selftest.c','tests/udp_worker.c')
            $sources=@($sources | Where-Object { $_ -notin $selftests })
        }
        $objects = @()
        $compiled = 0
        foreach ($source in $sources) {
            $object = "$out/" + ($source -replace '[/\\.]','_') + '.o'
            # Favor smaller implementations for bounded kernel paths.
            $optimize=if ($source -in @('kernel/core/trust_time_commands.c','lib/trust_time.c','network/tcp.c','network/netprobe.c','network/udp.c','drivers/storage/brcm_control.c','drivers/storage/brcm_assoc.c','drivers/storage/pi5_wifi_probe.c',
                'drivers/display/simple_framebuffer.c','drivers/display/framebuffer_terminal.c','kernel/core/framebuffer_commands.c','kernel/core/dt_property.c','kernel/core/main.c',
                'drivers/platform/pi5_health.c','drivers/platform/pi5_mailbox.c','kernel/core/platform_health_commands.c',
                'kernel/core/dt_resources.c','kernel/core/device_inventory.c','kernel/core/console.c','kernel/memory/boot_memory.c',
                'kernel/core/resources.c','kernel/core/resource_report.c','kernel/core/app_files.c','kernel/core/storage_commands.c',
                'kernel/core/rp1_commands.c','drivers/platform/rp1_probe.c','kernel/core/rp1_dma_command.c','drivers/platform/rp1_dma_test.c',
                'filesystem/vfs.c','filesystem/fat32.c','drivers/storage/partition.c','filesystem/kfile.c','filesystem/ramfs.c','filesystem/data_extents.c',
                'arch/aarch64/interrupts/irq.c','drivers/irq/gic.c','drivers/irq/gic_dt.c','drivers/irq/bcm2836_irq.c',
                'drivers/audio/media_audio.c','drivers/display/media_frame.c','drivers/display/virtio_gpu.c','drivers/storage/bcm283x_sd.c',
                'drivers/platform/rp1_msix.c','drivers/usb/pi5_usb_dt.c','kernel/core/usb_commands.c',
                'drivers/usb/xhci_observe.c','drivers/usb/xhci_test_report.c','drivers/usb/pi5_xhci_test.c','drivers/usb/usb_descriptors.c',
                'kernel/scheduler/tasks.c','kernel/scheduler/network_worker.c','kernel/scheduler/smp_lock.c','kernel/memory/pages.c','kernel/memory/smp_memory.c','drivers/storage/usb_bot.c','network/session.c',
                'kernel/memory/map.c','drivers/storage/sdhci.c','drivers/storage/pi5_sd.c','drivers/storage/pi5_sd_probe.c',
                'kernel/core/process_commands.c','kernel/process/user_heap.c','kernel/process/elf_app.c',
                'kernel/memory/mmu_tables.c','kernel/memory/heap.c',
                'kernel/memory/page_commands.c','kernel/memory/heap_commands.c','drivers/storage/brcm_scan.c','drivers/storage/brcm_firmware.c',
                'drivers/storage/sdio.c','drivers/platform/rp1_eth.c','drivers/platform/rp1_eth_loop.c','drivers/storage/brcm_sdio.c',
                'drivers/storage/brcm_auth.c','drivers/storage/brcm_auth_probe.c','drivers/storage/brcm_join_probe.c','drivers/storage/brcm_sae_probe.c',
                'arch/aarch64/mmu/runtime.c','drivers/random/pi5_rng200.c','drivers/reset/reset_dt.c','drivers/reset/watchdog.c','drivers/storage/wifi_target.c','drivers/storage/brcm_chip.c',
                'drivers/gpio/pl061.c','drivers/gpio/rp1_bus.c','drivers/uart/bt_hci.c','drivers/storage/nvme_core.c',
                'network/dns.c','kernel/process/app_env.c','kernel/process/app_profile.c','drivers/storage/pi5_wifi_power.c',
                'lib/wpa_probe.c','lib/wpa_kde.c','lib/wpa_rsn.c','lib/aes_selftest.c','lib/p256_selftest.c','lib/sae_session_selftest.c',
                'lib/sae_h2e_selftest.c','lib/wpa_retry_selftest.c','lib/wpa_keys_selftest.c','drivers/storage/block.c','kernel/interrupts/exception.c',
                'kernel/core/fs_commands.c','kernel/core/file_commands.c','kernel/memory/fdt_memory.c','network/dhcp.c',
                'filesystem/persist.c','kernel/process/process.c','kernel/process/lifecycle.c','kernel/process/image.c','kernel/process/services.c','kernel/process/vm.c',
                'kernel/process/ipc.c','kernel/process/signal.c','kernel/process/sched_broker.c','kernel/process/terminal.c',
                'kernel/process/fd.c','drivers/usb/xhci_enumerate.c','drivers/usb/xhci_test.c',
                'arch/aarch64/boot/cpu_commands.c','kernel/core/cpu_topology.c','arch/aarch64/boot/smp.c') -or
                ($Target -eq 'rpi5' -and $source -in @(
                'network/ethernet_ipv4.c','drivers/platform/pi5_pcie.c','kernel/core/pcie_commands.c',
                'drivers/storage/brcm_prepare.c','drivers/storage/brcm_start.c',
                'drivers/storage/brcm_keys.c','drivers/random/rng200.c','kernel/core/console_input.c',
                'kernel/core/wifi_files.c','kernel/process/app_args.c','network/netprobe_selftest.c',
                'kernel/core/reboot.c','drivers/usb/pi5_dma.c','kernel/scheduler/policy.c','kernel/process/user_mmu.c',
                'network/dhcp_selftest.c','lib/crypto.c','kernel/interrupts/irq_work.c','lib/aes.c','lib/sha256.c',
                'kernel/core/package.c','lib/ecdsa.c','lib/sae_session.c'))) { @('-Os') } else { @() }
            if ($Target -eq 'rpi5' -and $source -eq 'kernel/interrupts/exception.c') {
                $optimize=@($optimize)+@('-fno-tree-switch-conversion')
            }
            if ($source -in @('lib/sha256.c','lib/aes.c','lib/crypto_ce.c','arch/aarch64/crypto/ce.S')) {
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
                if ($source -notin @('kernel/memory/heap.c','lib/memory.c')) {
                    $optimize+=@('-fsanitize=kernel-address','--param=asan-instrumentation-with-call-threshold=0',
                        '--param=asan-stack=0','--param=asan-globals=0')
                }
            }
            # Keep shared CPU paths on the Armv8.0 baseline for the A53 and A76 profiles.
            $sourceCpu=if ($source -in @('arch/aarch64/boot/cpu_commands.c','arch/aarch64/boot/smp.c',
                'arch/aarch64/mmu/runtime.c','kernel/scheduler/smp_lock.c','kernel/memory/heap.c',
                'kernel/memory/pages.c','kernel/memory/smp_memory.c','drivers/uart/pl011.c')) { 'cortex-a53' } else { $cpu }
            $seed=if ($Compiler -eq 'Gcc') { @("-frandom-seed=$source") } else { @() }
            $arguments=$common + $optimize + $seed + @("-mcpu=$sourceCpu",'-c',$source,'-o',$object)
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
