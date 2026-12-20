$ErrorActionPreference = 'Stop'
$runner = Join-Path $PSScriptRoot 'test-pi5-hil.ps1'
$old = Join-Path $PSScriptRoot '../proofs/pi5-hardware-acceptance-2026-12-05.txt'
& $runner -Replay $old -DataFormat v5

$scratch = [IO.Path]::GetTempFileName()
$v7 = @'
OurOS: AArch64 kernel booted
Board=rpi5-header entered EL2 running EL1
> bootslot
Firmware boot partition=4 tryboot=1
Mounted /boot partition=4 source=firmware
> datacheck
PASS: OurFS v7 inode reachability, extent ownership and allocation bitmap.
> cat /data/acceptance.txt
ouros-release-acceptance-sentinel
> fileinfo
Open files: 0/16
'@
function Reject-Replay {
    param([string]$Contents, [hashtable]$Arguments)
    [IO.File]::WriteAllText($scratch, $Contents)
    try { & $runner -Replay $scratch @Arguments }
    catch {
        if ($_.Exception.Message -ne 'One or more proof captures failed verification.') { throw }
        return
    }
    throw 'An invalid HIL transcript passed replay.'
}
try {
    [IO.File]::WriteAllText($scratch, $v7)
    & $runner -Replay $scratch -DataFormat v7 -ExpectedSlot B -ExpectedTryboot 1 -ExpectedSentinel 'ouros-release-acceptance-sentinel'
    $v7Ordinary = $v7.Replace('tryboot=1','tryboot=0')
    [IO.File]::WriteAllText($scratch, $v7Ordinary)
    & $runner -Replay $scratch -DataFormat v7 -ExpectedTryboot 0
    Reject-Replay $v7 @{DataFormat='v5'}
    Reject-Replay $v7 @{DataFormat='v7'; ExpectedTryboot='0'}
    Reject-Replay ($v7.Replace('Mounted /boot partition=4','Mounted /boot partition=1')) @{DataFormat='v7'; ExpectedSlot='B'}
    Reject-Replay ($v7.Replace('ouros-release-acceptance-sentinel','changed')) @{DataFormat='v7'; ExpectedSentinel='ouros-release-acceptance-sentinel'}
    $v5 = $v7.Replace('PASS: OurFS v7 inode reachability, extent ownership and allocation bitmap.',
        "PASS: unrelated check`nMounted /data bank=0 generation=10`nbank=0 status=valid generation=9 matches_mounted=yes")
    Reject-Replay $v5 @{DataFormat='v5'}

    $platform = $v7Ordinary + "`n" + @'
> resinfo
Resource claims: 8/16
> rp1dmatest
PASS: RP1 DMA copied 64 bytes, guards intact, channel and claims restored.
> rp1dmatest cached
PASS: cached RP1 DMA copied 64 bytes, guards, cache state and claims restored.
> rp1irqtest
PASS: peripheral IRQ acknowledged, deferred outside IRQ, timer still running.
> rp1msiinfo
RP1 PCIe doorbell=0x000000fffffff000 inbound=unmapped
RP1 MSI-X preflight: firmware secondary bus unverified
> btloop
PASS: Bluetooth H4 framing, command encode and local-version loopback verified.
> btprobe
PASS: BCM43455 HCI_Reset + Local_Version manufacturer=0x000000000000000f
> btprobe
PASS: BCM43455 HCI_Reset + Local_Version manufacturer=0x000000000000000f
> sdscan
sdtest: no card detected.
> pcienvme
PCIe NVMe probe requires a firmware-enabled external controller.
> mediacheck
PASS: media YUYV/RGB888 conversion, PCM tone stats, and UAC1 descriptor validation passed.
> ethloop
PASS: GEM looped back 96 bytes, guards intact, DMA page and claims released.
> rngtest
PASS: hardware source supplied two distinct 64-byte conditioned samples; sample bytes erased.
> cryptotest
PASS: HMAC-SHA256 and HKDF-SHA256 published known-answer tests.
> nettest
PASS: Ethernet/IPv4/UDP/DHCP public packet fixtures; no network I/O.
PASS: ARP/ICMP gateway public packet fixtures; no network I/O.
PASS: DNS A query/compressed-answer public fixtures; no network I/O.
> rp1spitest
RP1 bus test skipped: disabled in device tree.
> rp1pwmtest
RP1 bus test skipped: live PCIe register span unavailable.
> resinfo
Resource claims: 8/16
> fileinfo
Open files: 0/16
>
'@
    [IO.File]::WriteAllText($scratch,$platform)
    $out=@(& $runner -Replay $scratch -DataFormat v7 -Platform -Rp1BusTests)
    foreach ($expected in @('PASS rp1irqtest','PASS btprobe','SKIP rp1msiinfo','SKIP sdscan','SKIP pcienvme','SKIP rp1spitest','SKIP rp1pwmtest')) {
        if ($expected -notin $out) { throw "Platform replay omitted $expected." }
    }
    $msi = $platform + "`n" + @'
> rp1msiinfo bus
PASS: RP1 endpoint observed with temporary bus numbering and original registers restored.
> rp1msiinfo window
PASS: RP1 MIP window register readback and restore, BAR 4.
> rp1msiinfo vector
RP1 MSI-X preflight: temporary numbering requires idle, unclaimed RP1 DMA devices
>
'@
    [IO.File]::WriteAllText($scratch,$msi)
    $out=@(& $runner -Replay $scratch -DataFormat v7 -Platform -Rp1BusTests -Rp1MsiPreflight)
    foreach ($expected in @('PASS rp1msiinfo bus','PASS rp1msiinfo window','SKIP rp1msiinfo vector','SKIP rp1msiinfo')) {
        if ($expected -notin $out) { throw "MSI-X replay omitted $expected." }
    }
    $btPass='PASS: BCM43455 HCI_Reset + Local_Version manufacturer=0x000000000000000f'
    $first=$platform.IndexOf($btPass)
    $firstFailure=$platform.Remove($first,$btPass.Length).Insert($first,'Bluetooth HCI probe: timeout (claims restored)')
    $probeLine=[regex]::new('> btprobe\r?\n'+[regex]::Escape($btPass)+'\r?\n')
    $singleProbe=$probeLine.Replace($platform,'',1)
    $msiConflict=$platform.Replace('inbound=unmapped','inbound=conflict')
    $noFinalFileSample=$platform.Substring(0,$platform.LastIndexOf('> fileinfo'))
    foreach ($invalid in @($firstFailure,$singleProbe,$msiConflict,$noFinalFileSample)) {
        [IO.File]::WriteAllText($scratch,$invalid)
        $rejected=$false
        try { & $runner -Replay $scratch -DataFormat v7 -Platform -Rp1BusTests }
        catch {
            if ($_.Exception.Message -ne 'One or more Pi platform checks failed or were missing.') { throw }
            $rejected=$true
        }
        if (!$rejected) { throw 'Platform replay accepted an incomplete or failed hardware check.' }
    }
    $p1 = $v7Ordinary.Replace("OurOS: AArch64 kernel booted", "OurOS: AArch64 kernel booted`nBuild commit=f80cea73e22a-dirty") + "`n" + @'
> resinfo
Resource claims: 8/16
> appterm 15 /boot/GOVCHK.ELF filter
PASS: irreversible syscall filters, errno, SIGSYS and fork/exec inheritance.
process=0 path=/boot/GOVCHK.ELF state=exited code=0
> smpstart
Secondary CPUs online=3
> smpirq on
Secondary SGI routes ready.
> smppark
Secondary CPUs parked=3
> meminfo
managed_pages=1000 free_pages=900 allocated_pages=100
> smpstart
Secondary CPU 0x0000000000000100 resumed at EL1.
Secondary CPU 0x0000000000000200 resumed at EL1.
Secondary CPU 0x0000000000000300 resumed at EL1.
Secondary CPUs online=3
> smpipi
PASS: SMP IPI replies=3
> appmulti -t 30 /boot/SVCFUZZ.ELF /boot/SVCFUZZ.ELF /boot/SVCFUZZ.ELF /boot/SVCFUZZ.ELF
PASS: SVCFUZZ covered 142 syscall IDs with seed 85459731 and thread cleanup.
PASS: SVCFUZZ covered 142 syscall IDs with seed 85459731 and thread cleanup.
PASS: SVCFUZZ covered 142 syscall IDs with seed 85459731 and thread cleanup.
PASS: SVCFUZZ covered 142 syscall IDs with seed 85459731 and thread cleanup.
Multicore EL0 workers=3 peak=4 rounds=38
process=0 path=/boot/SVCFUZZ.ELF state=exited code=0
process=1 path=/boot/SVCFUZZ.ELF state=exited code=0
process=2 path=/boot/SVCFUZZ.ELF state=exited code=0
process=3 path=/boot/SVCFUZZ.ELF state=exited code=0
App resources restored; monitor ready.
> smpstop park
Secondary CPUs parked=3
Secondary CPUs stopped; restart available.
> meminfo
managed_pages=1000 free_pages=900 allocated_pages=100
> smpstart
Secondary CPU 0x0000000000000100 resumed at EL1.
Secondary CPU 0x0000000000000200 resumed at EL1.
Secondary CPU 0x0000000000000300 resumed at EL1.
Secondary CPUs online=3
> smpirq on
Secondary SGI routes ready.
> smpipi
PASS: SMP IPI replies=3
> smpstop park
Secondary CPUs parked=3
Secondary CPUs stopped; restart available.
> meminfo
managed_pages=1000 free_pages=900 allocated_pages=100
> fileinfo
Open files: 0/16
> resinfo
Resource claims: 8/16
>
'@
    [IO.File]::WriteAllText($scratch,$p1)
    & $runner -Replay $scratch -DataFormat v7 -P1
    $pass='PASS: SVCFUZZ covered 142 syscall IDs with seed 85459731 and thread cleanup.'
    $abiTable=Join-Path $PSScriptRoot '../docs/syscall-abi-v1.tsv'
    $syscallCount=@(Get-Content -LiteralPath $abiTable | Where-Object { $_ -cmatch '^syscall\s' }).Count
    [IO.File]::WriteAllText($scratch,$p1.Replace($pass,$pass.Replace('142',"$syscallCount")))
    & $runner -Replay $scratch -DataFormat v7 -P1
    $missingSweep=[regex]::new([regex]::Escape($pass)).Replace($p1,'',1)
    $mixedSweep=[regex]::new([regex]::Escape($pass)).Replace($p1,$pass.Replace('142',"$syscallCount"),1)
    $wrongResume=$p1.Replace('0x0000000000000300 resumed','0x0000000000000200 resumed')
    $firstFault=$p1.Replace('state=exited code=0','state=timeout code=124')
    $pageLeak=$p1 -replace 'free_pages=900 allocated_pages=100(?=\r?\n> fileinfo)','free_pages=899 allocated_pages=101'
    $claimLeak=$p1 -replace '(?m)Resource claims: 8/16(?=\r?\n>\s*\z)','Resource claims: 9/16'
    foreach ($invalid in @($missingSweep,$mixedSweep,$wrongResume,$firstFault,$pageLeak,$claimLeak)) {
        [IO.File]::WriteAllText($scratch,$invalid)
        $rejected=$false
        try { & $runner -Replay $scratch -DataFormat v7 -P1 }
        catch {
            if ($_.Exception.Message -notlike 'P1*') { throw }
            $rejected=$true
        }
        if (!$rejected) { throw 'P1 replay accepted incomplete evidence or a resource leak.' }
    }
} finally {
    [IO.File]::Delete($scratch)
}
Write-Output 'PASS: saved v5 proof, v7 boot checks, P1 lifecycle evidence, and named platform results.'
