[CmdletBinding()]
param([Parameter(Mandatory)][string]$Image,[switch]$Https)
$ErrorActionPreference='Stop'
. "$PSScriptRoot/windows-tools.ps1"
$source=(Resolve-Path -LiteralPath $Image).Path
$out=Join-Path $ProjectRoot 'build/handoff-test'
$kernel=Join-Path $out 'kernel.bin'
$scratch=Join-Path $out ('qnet-'+[guid]::NewGuid().ToString('N')+'.img')
Copy-Item -LiteralPath $source -Destination $scratch
$si=New-Object Diagnostics.ProcessStartInfo
$si.FileName=$QemuExe
$si.Arguments="-machine virt-9.2,virtualization=on,secure=off -cpu cortex-a76 -accel tcg -smp 1 -m 128 -display none -monitor none -serial stdio -kernel `"$kernel`" -global virtio-mmio.force-legacy=false -device virtio-rng-device -device virtio-net-device,netdev=lan -netdev user,id=lan,restrict=off -object filter-dump,id=trace,netdev=lan,file=`"$(Join-Path $out 'virtio-net-qemu.pcap')`" -device qemu-xhci,id=xhci,p3=0 -drive file=`"$scratch`",if=none,format=raw,id=disk -device usb-storage,bus=xhci.0,drive=disk -append ouros.startup=monitor"
$si.UseShellExecute=$false
$si.CreateNoWindow=$true
$si.RedirectStandardInput=$true
$si.RedirectStandardOutput=$true
$si.RedirectStandardError=$true
$qemu=New-Object Diagnostics.Process
$qemu.StartInfo=$si
$fixtureInfo=New-Object Diagnostics.ProcessStartInfo
$fixtureInfo.FileName=(Get-Command node -ErrorAction Stop).Source
$fixtureInfo.Arguments='"'+(Join-Path $ProjectRoot 'tests/virtio_net_fixture.mjs')+'"'
$fixtureInfo.UseShellExecute=$false
$fixtureInfo.CreateNoWindow=$true
$fixtureInfo.RedirectStandardOutput=$true
$fixtureInfo.RedirectStandardError=$true
$fixture=New-Object Diagnostics.Process
$fixture.StartInfo=$fixtureInfo
$capture=New-Object Text.StringBuilder
$pending=$null
$log=Join-Path $out 'virtio-net-qemu.log'
function Enter-Guest([string]$Line,[int]$Delay=400) {
    foreach ($key in ($Line+"`r`n").ToCharArray()) {
        $qemu.StandardInput.Write($key)
        $qemu.StandardInput.Flush()
        Start-Sleep -Milliseconds 8
    }
    Start-Sleep -Milliseconds $Delay
}
function Wait-Guest([string]$Pattern,[int]$Seconds=25) {
    $limit=[Diagnostics.Stopwatch]::StartNew()
    do {
        if (!$script:pending) { $script:pending=$qemu.StandardOutput.ReadLineAsync() }
        $remaining=[int]($Seconds*1000-$limit.ElapsedMilliseconds)
        if ($remaining -le 0 -or !$script:pending.Wait($remaining)) { break }
        $line=$script:pending.Result
        $script:pending=$null
        if ($null -eq $line) { break }
        [void]$capture.AppendLine($line)
        if ($line -match $Pattern) { return }
    } while ($true)
    throw "Missing guest output '$Pattern'. See $log"
}
try {
    if (!$fixture.Start()) { throw 'Cannot start the localhost fixture' }
    $announcement=$fixture.StandardOutput.ReadLineAsync()
    if (!$announcement.Wait(5000) -or !$announcement.Result) {
        if ($fixture.HasExited) { throw $fixture.StandardError.ReadToEnd() }
        throw 'Localhost fixture did not start'
    }
    $ports=$announcement.Result | ConvertFrom-Json
    if (!$qemu.Start()) { throw 'Cannot start QEMU' }
    $stderr=$qemu.StandardError.ReadToEndAsync()
    Wait-Guest 'Kernel monitor ready'
    Enter-Guest 'irqinit'
    Enter-Guest 'timerstart'
    Enter-Guest 'storageinit'
    Wait-Guest '/boot: FAT32'
    Enter-Guest 'datainit'
    Wait-Guest '/data: OurOS'
    Enter-Guest 'qnet up' 22500
    Enter-Guest 'qnet'
    Wait-Guest 'virtio-net ready address=10.0.2.15 gateway=10.0.2.2'
    Enter-Guest 'qnet ping 10.0.2.2' 5600
    Enter-Guest "qnet dns fixture.test 10.0.2.2 $($ports.dns4)" 3300
    Enter-Guest 'qnet'
    Wait-Guest 'echoes=7 .*answer=192.0.2.9'
    Enter-Guest "ntpdate 10.0.2.2 $($ports.sntp)"
    Wait-Guest 'SNTP UTC synchronized'
    Enter-Guest 'appshell'
    Wait-Guest 'OurOS EL0 shell'
    Enter-Guest "run /boot/UDPCHK.ELF 10.0.2.2 $($ports.udp4) fixture-v4"
    Wait-Guest 'PASS: UDP echo matched'
    Wait-Guest '^child exit=0$'
    Enter-Guest "run /boot/TCPCHK.ELF 10.0.2.2 $($ports.tcp4)"
    Wait-Guest 'PASS: TCP echoed 16384 bytes'
    Wait-Guest '^child exit=0$'
    Enter-Guest "run /boot/UDPCHK.ELF fec0::2 $($ports.udp6) fixture-v6"
    Wait-Guest 'PASS: UDP echo matched'
    Wait-Guest '^child exit=0$'
    Enter-Guest "run /boot/TCPCHK.ELF fec0::2 $($ports.tcp6)"
    Wait-Guest 'PASS: TCP echoed 16384 bytes'
    Wait-Guest '^child exit=0$'
    Enter-Guest "httpget 10.0.2.2 $($ports.http4) fixture.test /check 2"
    Wait-Guest '^child exit=0$'
    Enter-Guest 'bg 30 /boot/TCPSRV.ELF http 7001 /boot'
    Wait-Guest 'tcpsrv: listening on port 7001'
    Enter-Guest 'httpget 127.0.0.1 7001 fixture.test /CMDLINE.TXT 2'
    Wait-Guest '^child exit=0$'
    Enter-Guest 'waitall'
    Wait-Guest 'job pid=[0-9]+ exit=0'
    if ($Https) {
        Enter-Guest 'echo https-data-ok > /data/https-check'
        Wait-Guest '^child exit=0$'
        Enter-Guest 'bg 30 /boot/TCPSRV.ELF https 7002 /data /boot/QTESTCHN.DER /boot/QTESTKEY.BIN'
        Wait-Guest 'tcpsrv: listening on port 7002'
        Enter-Guest 'httpget 127.0.0.1 7002 fixture.test /https-check 2 /boot/QTESTRCA.DER'
        Wait-Guest '^child exit=0$' 40
        Enter-Guest 'waitall'
        Wait-Guest 'job pid=[0-9]+ exit=0'
    }
    Enter-Guest 'exit'
    Wait-Guest 'App resources restored'
    Enter-Guest 'qnet down'
    Wait-Guest 'virtio-net stopped'
    Enter-Guest 'accountadd fixture 1001 1002 4'
    Enter-Guest 'fixture-password'
    Enter-Guest 'fixture-password'
    Wait-Guest 'Account added'
    Enter-Guest 'appterm 45 /boot/LOGIN.ELF fixture'
    Wait-Guest 'Terminal assigned'
    Enter-Guest 'wrong-fixture-password'
    Wait-Guest 'Authentication failed'
    Wait-Guest 'App resources restored'
    Enter-Guest 'appterm 45 /boot/LOGIN.ELF fixture'
    Wait-Guest 'Terminal assigned'
    Enter-Guest 'fixture-password'
    Wait-Guest 'Authenticated session'
    Wait-Guest 'OurOS EL0 shell'
    Enter-Guest 'login'
    Wait-Guest '^uid=1001 gid=1002 capabilities=4$'
    Wait-Guest '^child exit=0$'
    Enter-Guest 'netstat check'
    Wait-Guest 'PASS: network diagnostics honor process permissions'
    Wait-Guest '^child exit=0$'
    Enter-Guest 'cat /data/.passwd'
    Wait-Guest 'shell: operation failed'
    Enter-Guest 'write /tmp/forbidden capability-test'
    Wait-Guest 'shell: operation failed|permission denied'
    Enter-Guest 'exit'
    Wait-Guest 'App resources restored'
    Enter-Guest 'fileinfo'
    Wait-Guest 'Open files: 0/'
    Enter-Guest 'poweroff'
    if (!$qemu.WaitForExit(5000) -or $qemu.ExitCode -ne 0) { throw "Guest did not power off. See $log" }
    $verified=$capture.ToString()
    if ($verified -notmatch 'global_active=yes' -or ([regex]::Matches($verified,'http-fixture-ok')).Count -ne 2 -or
        ([regex]::Matches($verified,'(?m)^ouros.startup=shell')).Count -ne 2 -or
        ($Https -and ([regex]::Matches($verified,'(?m)^https-data-ok')).Count -ne 2) -or
        $verified -match 'FATAL|Unknown command|FAIL:|fixture-password') { throw "Guest failure. See $log" }
    Write-Output 'PASS: virtio-net DHCP, ARP, ICMP, DNS, SNTP, dual-stack UDP/TCP, HTTP keep-alive and guest account isolation.'
    if ($Https) { Write-Output 'PASS: guest HTTPS client and server, intermediate chain and two requests per TLS connection.' }
} finally {
    foreach ($child in @($qemu,$fixture)) {
        try { if (!$child.HasExited) { $child.Kill();$child.WaitForExit() } }
        catch [InvalidOperationException] { }
    }
    if ($stderr) {
        if ($pending -and $pending.Result) { [void]$capture.AppendLine($pending.Result) }
        [void]$capture.Append($qemu.StandardOutput.ReadToEnd())
        [IO.File]::WriteAllText($log,$capture.ToString())
        $stderr.Result | Set-Content -Encoding ASCII (Join-Path $out 'virtio-net-qemu.stderr.log')
    }
    $fixture.Dispose()
    $qemu.Dispose()
    Remove-Item -LiteralPath $scratch -ErrorAction SilentlyContinue
}
