[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe',[string]$Image)
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    $out=(New-Item -ItemType Directory -Force build/framebuffer-tests).FullName
    $kernel=(Resolve-Path 'build/handoff-test/kernel.bin').Path
    $disk=if ($Image) { (Resolve-Path -LiteralPath $Image).Path }
    $plain=Join-Path $out 'plain.dtb'
    $valid=Join-Path $out 'valid.dtb'
    $bad=Join-Path $out 'bad-stride.dtb'
    $desktop=Join-Path $out 'desktop-bgr.dtb'
    & $QemuExe -machine "virt-9.2,virtualization=off,secure=off,dumpdtb=$plain" -cpu cortex-a53 -m 128 -display none -monitor none -serial null -net none
    if ($LASTEXITCODE) { throw 'DTB generation failed' }
    & node tests/framebuffer_dtb.mjs $plain $valid valid
    if ($LASTEXITCODE) { throw 'Framebuffer fixture generation failed' }
    & node tests/framebuffer_dtb.mjs $plain $bad bad-stride
    if ($LASTEXITCODE) { throw 'Bad-stride fixture generation failed' }
    & node tests/framebuffer_dtb.mjs $plain $desktop desktop
    if ($LASTEXITCODE) { throw 'Desktop fixture generation failed' }
    $fixture=Join-Path $out 'framebuffer-host.exe'
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Iinclude tests/framebuffer_host.c drivers/display/simple_framebuffer.c drivers/display/framebuffer_terminal.c kernel/core/dt_property.c kernel/memory/fdt_memory.c kernel/memory/map.c kernel/memory/mmu_tables.c -o $fixture
    if ($LASTEXITCODE) { throw 'Framebuffer native test build failed' }
    & $fixture $plain $valid $bad
    if ($LASTEXITCODE) { throw 'Framebuffer native tests failed' }

    $width=320
    $height=192
    $stride=1288
    $guard=8
    function Send-Qmp($inputStream,$outputStream,[hashtable]$Command) {
        $outputStream.WriteLine(($Command | ConvertTo-Json -Compress -Depth 4))
        do {
            $line=$inputStream.ReadLine()
            if (!$line) { throw 'QMP disconnected' }
            $reply=$line | ConvertFrom-Json
        } while ($reply.event)
        if ($reply.error) { throw $reply.error.desc }
    }

    function Run-Framebuffer([string]$Name,[string]$Cpu,[string]$Virt,[string]$Dtb,[bool]$Draw,[string]$Expected,[bool]$DesktopTest=$false) {
        $probe=[Net.Sockets.TcpListener]::new([Net.IPAddress]::Loopback,0)
        $probe.Start()
        try { $port=$probe.LocalEndpoint.Port } finally { $probe.Stop() }
        $si=New-Object Diagnostics.ProcessStartInfo
        $si.FileName=$QemuExe
        $si.Arguments="-machine virt-9.2,virtualization=$Virt,secure=off -cpu $Cpu -accel tcg -m 128 -smp 1 -display none -monitor none -net none -serial stdio -kernel `"$kernel`" -qmp tcp:127.0.0.1:${port},server=on,wait=off"
        if ($Dtb) { $si.Arguments+=" -dtb `"$Dtb`"" }
        $deviceTest=$Draw -and $disk
        if ($deviceTest) {
            $si.Arguments+=" -global virtio-mmio.force-legacy=false -drive file=`"$disk`",if=none,format=raw,readonly=on,id=fbtestdisk -device virtio-blk-device,drive=fbtestdisk"
        }
        $si.UseShellExecute=$false
        $si.CreateNoWindow=$true
        $si.RedirectStandardInput=$true
        $si.RedirectStandardOutput=$true
        $si.RedirectStandardError=$true
        $p=New-Object Diagnostics.Process
        $p.StartInfo=$si
        $started=$false
        $client=$null
        $reader=$null
        $writer=$null
        try {
            if (!$p.Start()) { throw 'QEMU did not start' }
            $started=$true
            $stdout=$p.StandardOutput.ReadToEndAsync()
            $stderr=$p.StandardError.ReadToEndAsync()
            Start-Sleep -Milliseconds 1000
            if ($p.HasExited) { throw $stderr.Result }
            $client=[Net.Sockets.TcpClient]::new('127.0.0.1',$port)
            $net=$client.GetStream()
            $net.ReadTimeout=4000
            $reader=[IO.StreamReader]::new($net)
            $writer=[IO.StreamWriter]::new($net,[Text.UTF8Encoding]::new($false))
            $writer.AutoFlush=$true
            $hello=$reader.ReadLine() | ConvertFrom-Json
            if (!$hello.QMP) { throw 'Unexpected QMP greeting' }
            Send-Qmp $reader $writer @{execute='qmp_capabilities'}
            $commands=@('fbinfo','fbtest')
            if ($DesktopTest) { $commands=@('fbinfo','meminfo','desktop on','desktop stats','desktop off','meminfo') }
            if ($Draw) {
                $commands+=@('meminfo','fbon','meminfo','fbinfo','fbansi','clear','echo HDMI mirror proof','fboff','meminfo')
            }
            if ($deviceTest) {
                $switchKey=[string][char]30
                $commands+=@('storageinit','irqinit','timerstart','appexec /boot/FSCHK.ELF fb',
                    'fbon','appvts','echo first-console',
                    @{Text=$switchKey+'2'},'echo second-console',
                    @{Text=$switchKey+'1';Shot='vt1-restored'},@{Text=$switchKey+'2'},'exit',
                    @{Text=$switchKey+'3'},'exit',@{Text=$switchKey+'4'},'exit','exit','fboff')
            }
            $commands+=@('echo UART still works','heaptest','halt')
            $shots=@{}
            foreach ($command in $commands) {
                $text=if ($command -is [hashtable]) { $command.Text } else { $command+"`r`n" }
                foreach ($c in $text.ToCharArray()) {
                    $p.StandardInput.Write($c)
                    $p.StandardInput.Flush()
                    Start-Sleep -Milliseconds 5
                }
                Start-Sleep -Milliseconds 220
                $shot=if ($command -is [hashtable]) { $command.Shot }
                    elseif ($DesktopTest -and $command -eq 'desktop stats') { 'desktop' }
                    elseif ($Draw -and $command -eq 'fbtest') { 'bars' }
                    elseif ($Draw -and $command -eq 'fbansi') { 'ansi' }
                    elseif ($Draw -and $command -eq 'echo HDMI mirror proof') { 'text' }
                    elseif ($Draw -and $command -eq 'fboff') { 'off' }
                    elseif ($command -eq 'echo first-console') { 'vt1' }
                    elseif ($command -eq 'echo second-console') { 'vt2' }
                    elseif ($Draw -and $command -eq 'echo UART still works') { 'serial' }
                if ($shot) {
                    $file=Join-Path $out "$Name-$shot.bin"
                    $scanRows=if ($DesktopTest) { 256 } else { $height }
                    Send-Qmp $reader $writer @{execute='pmemsave';arguments=@{
                        val=0x46000000-$guard;size=$stride*$scanRows+2*$guard;filename=$file
                    }}
                    $shots[$shot]=[IO.File]::ReadAllBytes($file)
                }
            }
            if (!$p.HasExited) { $p.Kill() }
            $p.WaitForExit()
            $log=$stdout.Result
            $log | Set-Content -Encoding ASCII (Join-Path $out "$Name.log")
            $stderr.Result | Set-Content -Encoding ASCII (Join-Path $out "$Name.stderr.log")
            foreach ($fragment in @($Expected,'MMU enabled: kernel code RO executable','UART still works','PASS: heap alignment','CPU halted.')) {
                if (!$log.Contains($fragment)) { throw "$Name missing '$fragment' (see log)" }
            }
            if ($log.Contains('FATAL') -or $log.Contains('FAIL:') -or
                ($Draw -ne $log.Contains('Framebuffer test drawn.'))) { throw "$Name unexpected drawing or guest failure" }
            if ($DesktopTest) {
                $bytes=$shots['desktop']
                if (!$log.Contains('Framebuffer desktop active.') -or $log -notmatch 'Desktop frames=[1-9]' -or
                    [BitConverter]::ToUInt32($bytes,$guard+38*$stride+43*4) -ne 0xff8a5426L) {
                    throw "$Name failed desktop start or BGR color conversion"
                }
                $counts=[regex]::Matches($log,'(?m)^managed_pages=\d+ free_pages=\d+ allocated_pages=\d+\r?$')
                if ($counts.Count -ne 2 -or $counts[0].Value -ne $counts[1].Value) { throw "$Name desktop leaked pages" }
                for ($y=0;$y -lt 256;++$y) {
                    if ([BitConverter]::ToUInt64($bytes,$guard+$y*$stride+$width*4)) { throw "$Name changed row padding" }
                }
            }
            if ($deviceTest) {
                if (!$log.Contains('PASS: framebuffer device geometry, positioned pixel I/O and restore.') -or
                    !$log.Contains('[OurOS VT 4]') -or !$log.Contains('App resources restored; monitor ready.')) {
                    throw "$Name framebuffer device or console checks failed"
                }
                $first=[Convert]::ToBase64String($shots['vt1'])
                if ($first -ceq [Convert]::ToBase64String($shots['vt2']) -or
                    $first -cne [Convert]::ToBase64String($shots['vt1-restored'])) {
                    throw "$Name virtual console scanout was not independent and restored"
                }
            }
            if ($Draw) {
                foreach ($fragment in @('OurOS HDMI console mirror on.','HDMI console mirror off.',
                    'HDMI text columns=40 rows=12 shadow_pages=1')) {
                    if (!$log.Contains($fragment)) { throw "$Name missing '$fragment'" }
                }
                $bars=$shots['bars']
                $colors=@(0xffff0000L,0xff00ff00L,0xff0000ffL,0xffffffffL)
                foreach ($y in @(0,($height-1))) {
                    for ($x=0;$x -lt $width;++$x) {
                        if ([BitConverter]::ToUInt32($bars,$guard+$y*$stride+$x*4) -ne $colors[[Math]::Floor($x/80)]) {
                            throw "$Name incorrect pixel at ($x,$y)"
                        }
                    }
                }
                foreach ($bytes in $shots.Values) {
                    for ($i=0;$i -lt $guard;++$i) {
                        if ($bytes[$i] -or $bytes[$bytes.Length-1-$i]) { throw "$Name changed a guard byte" }
                    }
                    for ($y=0;$y -lt $height;++$y) {
                        if ([BitConverter]::ToUInt64($bytes,$guard+$y*$stride+$width*4)) { throw "$Name changed row padding" }
                    }
                }
                $ansi=$shots['ansi']
                $red=$false
                $green=$false
                for ($y=0;$y -lt 32;++$y) {
                    for ($x=0;$x -lt 40;++$x) {
                        $pixel=[BitConverter]::ToUInt32($ansi,$guard+$y*$stride+$x*4)
                        if ($y -lt 16 -and $pixel -eq 0xffff5555L) { $red=$true }
                        if ($y -ge 16 -and $pixel -eq 0xff55ff55L) { $green=$true }
                    }
                }
                if (!$red -or !$green) { throw "$Name ANSI colors or row positioning failed" }
                $allocated=@([regex]::Matches($log,'(?m)^managed_pages=\d+ free_pages=\d+ allocated_pages=(\d+)') |
                    ForEach-Object { [int]$_.Groups[1].Value })
                if ($allocated.Count -ne 3 -or $allocated[1] -ne $allocated[0]+1 -or $allocated[2] -ne $allocated[0]) {
                    throw "$Name framebuffer shadow allocation or release differed"
                }
                $painted=$false
                for ($i=$guard;$i -lt $guard+$stride*20;$i+=4) {
                    if ([BitConverter]::ToUInt32($shots['text'],$i) -eq 0xffffffffL) { $painted=$true;break }
                }
                if (!$painted -or [Convert]::ToBase64String($shots['off']) -cne [Convert]::ToBase64String($shots['serial'])) {
                    throw "$Name text mirror or disable failed"
                }
            }
            Write-Output "PASS: $Name"
        } finally {
            if ($writer) { $writer.Dispose() }
            if ($reader) { $reader.Dispose() }
            if ($client) { $client.Dispose() }
            if ($started -and !$p.HasExited) { $p.Kill();$p.WaitForExit() }
            $p.Dispose()
        }
    }
    Run-Framebuffer 'framebuffer-a53' 'cortex-a53' 'off' $valid $true 'Framebuffer: firmware 320x192 x8r8g8b8 stride=1288'
    Run-Framebuffer 'framebuffer-a76' 'cortex-a76' 'on' $valid $true 'Framebuffer: firmware 320x192 x8r8g8b8 stride=1288'
    Run-Framebuffer 'framebuffer-bad-stride' 'cortex-a53' 'off' $bad $false 'Framebuffer: unsupported format or unsafe geometry.'
    Run-Framebuffer 'framebuffer-headless' 'cortex-a76' 'on' '' $false 'Framebuffer: no enabled firmware simple-framebuffer.'
    Run-Framebuffer 'framebuffer-desktop-bgr' 'cortex-a76' 'on' $desktop $false 'Framebuffer: firmware 320x256 x8b8g8r8 stride=1288' $true
} finally { Pop-Location }
