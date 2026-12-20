# Run the monitor/shell acceptance matrix over the Pi's header UART.
[CmdletBinding()]
param(
    [ValidatePattern('^COM[1-9][0-9]*$')][string]$Port='COM3',
    [ValidateRange(1200,1000000)][int]$Baud=115200,
    [string]$Capture,
    [string]$BootDirectory,
    [string]$Package,
    [ValidateSet('A','B')][string]$ExpectedSlot,
    [ValidateSet('0','1')][string]$ExpectedTryboot,
    [ValidateSet('Auto','v5','v7')][string]$DataFormat='Auto',
    [string]$ExpectedSentinel,
    [string]$ReleaseManifest,
    [string[]]$Replay,
    [switch]$ApplyBootUpdate,
    [switch]$UpdateMatrix,
    [switch]$P1,
    [switch]$Platform,
    [switch]$Rp1BusTests,
    [switch]$Rp1MsiPreflight
)
$ErrorActionPreference='Stop'
$releaseDigest=$null
if ($ReleaseManifest) {
    if (!$ExpectedSlot -or !$PSBoundParameters.ContainsKey('ExpectedTryboot') -or !$ExpectedSentinel -or $DataFormat -ne 'v7') {
        throw '-ReleaseManifest requires -ExpectedSlot, -ExpectedTryboot, -ExpectedSentinel and -DataFormat v7.'
    }
    $ReleaseManifest=(Resolve-Path -LiteralPath $ReleaseManifest).Path
    $release=Get-Content -LiteralPath $ReleaseManifest -Raw | ConvertFrom-Json
    $partition=if ($ExpectedSlot -eq 'A') { '1' } else { '4' }
    $releaseDigest=$release.boot_kernels.$partition
    if ($release.target -cne 'pi5' -or $releaseDigest -cnotmatch '^[a-f0-9]{64}$') { throw 'Invalid Pi release manifest.' }
}
if ($Rp1BusTests -and !$Platform) { throw '-Rp1BusTests requires -Platform.' }
if ($Rp1MsiPreflight -and !$Platform) { throw '-Rp1MsiPreflight requires -Platform.' }
$platformChecks=[ordered]@{
    'rp1dmatest' = @('PASS: RP1 DMA copied', 'RP1 DMA test unavailable:')
    'rp1dmatest cached' = @('PASS: cached RP1 DMA copied', 'RP1 DMA test unavailable:')
    'rp1irqtest' = @('PASS: peripheral IRQ acknowledged', 'Peripheral IRQ test .*unavailable')
    'rp1msiinfo' = @('PASS: RP1 endpoint MSI-X interrupt delivered', 'firmware secondary bus unverified|endpoint MSI-X delivery unverified|^RP1 MSI-X bus=')
    'btloop' = @('PASS: Bluetooth H4 framing', '(?!)')
    'btprobe' = @('PASS: BCM43455 HCI_Reset \+ Local_Version', 'Bluetooth HCI probe skipped: (?:disabled or unmapped|board pin mapping unverified)')
    'sdscan' = @('PASS: .*?(?:microSD|SD)|PASS: read-only SD', 'no card detected')
    'pcienvme' = @('PASS: NVMe .*read', 'NVMe BAR0 bus=|requires a firmware-enabled external controller|endpoint unavailable|link is not up')
    'mediacheck' = @('PASS: media YUYV/RGB888 conversion', '(?!)')
    'ethloop' = @('PASS: GEM looped back', 'Run ethdown before ethloop')
    'rngtest' = @('PASS: hardware source supplied', 'No platform RNG available')
    'cryptotest' = @('PASS: HMAC-SHA256 and HKDF-SHA256', '(?!)')
    'nettest' = @('(?s)PASS: Ethernet/IPv4/UDP/DHCP.*PASS: ARP/ICMP.*PASS: DNS', '(?!)')
}
if ($Rp1BusTests) {
    $platformChecks['rp1spitest']=@('PASS: RP1 bus test passed and claims restored', 'RP1 bus test skipped:|RP1 bus node unavailable')
    $platformChecks['rp1pwmtest']=$platformChecks['rp1spitest']
}
$preflight=[ordered]@{}
if ($Rp1MsiPreflight) {
    $busy='temporary numbering requires idle, unclaimed RP1 DMA devices'
    $preflight['rp1msiinfo bus']=@('PASS: RP1 endpoint observed with temporary bus numbering', $busy)
    $preflight['rp1msiinfo window']=@('PASS: RP1 MIP window register readback and restore', "$busy|RP1 MIP window test requires")
    $preflight['rp1msiinfo vector']=@('PASS: RP1 GEM masked MSI-X vector programmed and restored', "$busy|RP1 vector test requires")
}
$captureChecks=$preflight+$platformChecks
$p1Steps=@()
if ($P1) {
    $abiTable=Join-Path $PSScriptRoot '../docs/syscall-abi-v1.tsv'
    $p1SyscallCount=@(Get-Content -LiteralPath $abiTable | Where-Object { $_ -cmatch '^syscall\s' }).Count
    $resume=@('^Secondary CPUs online=3\b')
    foreach ($affinity in '0000000000000100','0000000000000200','0000000000000300') {
        $resume+="^Secondary CPU 0x$affinity resumed at EL1\."
    }
    $fuzz=(1..4 | ForEach-Object { '/boot/SVCFUZZ.ELF' }) -join ' '
    $fuzzResults=@('^Multicore EL0 workers=3 peak=4\b','^App resources restored')
    foreach ($lane in 0..3) {
        $fuzzResults+="^process=$lane path=/boot/SVCFUZZ\.ELF state=exited code=0\b"
    }
    $p1Steps=@(
        @{Command='resinfo'; Patterns=@('^Resource claims: \d+/\d+\b')},
        @{Command='appterm 15 /boot/GOVCHK.ELF filter'; Timeout=30; Patterns=@(
            '^PASS: irreversible syscall filters, errno, SIGSYS and fork/exec inheritance\.',
            '^process=0 path=/boot/GOVCHK\.ELF state=exited code=0\b')},
        @{Command='smpstart'; Patterns=@('^Secondary CPUs online=3\b')},
        @{Command='smpirq on'; Patterns=@('^Secondary SGI routes ready\.')},
        @{Command='smppark'; Patterns=@('^Secondary CPUs parked=3\b')},
        @{Command='meminfo'; Patterns=@('^managed_pages=\d+ free_pages=\d+ allocated_pages=\d+\b')},
        @{Command='smpstart'; Patterns=$resume},
        @{Command='smpipi'; Patterns=@('^PASS: SMP IPI replies=3\b')},
        @{Command="appmulti -t 30 $fuzz"; Timeout=45; Patterns=$fuzzResults; Fuzz=$true},
        @{Command='smpstop park'; Patterns=@('^Secondary CPUs parked=3\b','^Secondary CPUs stopped; restart available\.')},
        @{Command='meminfo'; Patterns=@('^managed_pages=\d+ free_pages=\d+ allocated_pages=\d+\b')},
        @{Command='smpstart'; Patterns=$resume},
        @{Command='smpirq on'; Patterns=@('^Secondary SGI routes ready\.')},
        @{Command='smpipi'; Patterns=@('^PASS: SMP IPI replies=3\b')},
        @{Command='smpstop park'; Patterns=@('^Secondary CPUs parked=3\b','^Secondary CPUs stopped; restart available\.')},
        @{Command='meminfo'; Patterns=@('^managed_pages=\d+ free_pages=\d+ allocated_pages=\d+\b')},
        @{Command='fileinfo'; Patterns=@('^Open files: 0/\d+\b')},
        @{Command='resinfo'; Patterns=@('^Resource claims: \d+/\d+\b')}
    )
}

function Confirm-P1Response($Step,[string]$Body) {
    foreach ($pattern in $Step.Patterns) {
        if ($Body -cnotmatch "(?m)$pattern") { throw "P1 '$($Step.Command)' missing expected output '$pattern'." }
    }
    if ($Step.Fuzz) {
        $sweeps=[regex]::Matches($Body,'(?m)^PASS: SVCFUZZ covered (\d+) syscall IDs\b')
        $counts=@($sweeps | ForEach-Object { [int]$_.Groups[1].Value } | Select-Object -Unique)
        if ($sweeps.Count -ne 4 -or $counts.Count -ne 1 -or
            ($counts[0] -ne $p1SyscallCount -and (!$Replay -or $counts[0] -ne 142))) {
            throw "P1 requires four completed SVCFUZZ sweeps covering $p1SyscallCount syscall IDs each."
        }
    }
}

function Confirm-P1Capture([string]$Path) {
    $capture=[IO.File]::ReadAllText((Resolve-Path -LiteralPath $Path).Path) -replace '\x00|\x1b\[[0-?]*[ -/]*[@-~]',''
    if ($capture -cnotmatch '(?m)^Build commit=[a-f0-9]{7,40}(?:-dirty)?\r?$' -or
        $capture -cnotmatch '(?m)^Board=rpi5-header ' -or
        [regex]::Matches($capture,'(?m)^OurOS: AArch64 kernel booted\r?$').Count -ne 1) {
        throw 'P1 requires a single stamped Pi 5 header UART boot.'
    }
    if ($capture -match 'quiescence unverified|CPU_ON pending|startup unverified|stack retained|park or cleanup unverified') {
        throw 'P1 capture contains a secondary CPU lifecycle failure.'
    }
    $blocks=[regex]::Matches($capture,'(?ms)^> ([^\r\n]+)\r?\n(.*?)(?=^(?:> |user:[^\r\n$]*\$ )|\z)')
    $baselines=@{}
    $position=0
    foreach ($step in $p1Steps) {
        while ($position -lt $blocks.Count -and $blocks[$position].Groups[1].Value.TrimEnd() -cne $step.Command) {
            ++$position
        }
        if ($position -ge $blocks.Count) { throw "P1 capture is missing '$($step.Command)'." }
        $body=$blocks[$position].Groups[2].Value
        Confirm-P1Response $step $body
        if ($step.Command -in 'meminfo','resinfo') {
            $totals=[regex]::Match($body,"(?m)$($step.Patterns[0])").Value
            if ($baselines.ContainsKey($step.Command) -and $baselines[$step.Command] -cne $totals) {
                throw "P1 '$($step.Command)' baseline changed from '$($baselines[$step.Command])' to '$totals'."
            }
            $baselines[$step.Command]=$totals
        }
        ++$position
    }
    Write-Output 'PASS: Pi 5 P1 four syscall sweeps, policy, worker park/resume, SGI replies, resident restart and resource baselines.'
}

function Show-PlatformResults([string]$Path) {
    $results=@{}
    $resourceSamples=0
    $fileSamples=0
    $command=''
    $response=[Text.StringBuilder]::new()
    foreach ($line in @([IO.File]::ReadAllLines($Path)) + '>') {
        $clean=($line -replace '\x00|\x1b\[[0-?]*[ -/]*[@-~]','').TrimEnd()
        if ($command -eq 'resinfo' -and $clean -match '^Resource claims: \d+/\d+$') { ++$resourceSamples }
        if ($command -eq 'fileinfo' -and $clean -match '^Open files: 0/\d+\b') { ++$fileSamples }
        if ($clean -match '^(?:> ?|user:[^$]*\$ ?)(.*)$') {
            $next=$Matches[1]
            if ($captureChecks.Contains($command)) {
                $pass,$skip=$captureChecks[$command]
                $body=$response.ToString()
                $status=if ($body -match '(?m)^(?:FAIL:|FATAL|Unknown command\.|Serial receive error)' -or
                    ($command -like 'rp1msiinfo*' -and $body -match 'inbound=(?:conflict|unverified)|restore unverified')) { 'FAIL' }
                    elseif ($body -match $pass) { 'PASS' }
                    elseif ($body -match ('(?m)'+$skip)) { 'SKIP' }
                    else { 'FAIL' }
                $results[$command]=@($results[$command] | Where-Object { $_ }) + $status
            }
            $command=$next
            $null=$response.Clear()
        } elseif ($captureChecks.Contains($command)) {
            $null=$response.AppendLine($clean)
        }
    }
    $failed=$false
    foreach ($name in $captureChecks.Keys) {
        $samples=$results[$name]
        $required=if ($name -eq 'btprobe') { 2 } else { 1 }
        $result=if ('FAIL' -in $samples) { 'FAIL' }
            elseif (!$samples -or $samples.Count -lt $required) { 'MISSING' }
            elseif ('SKIP' -in $samples) { 'SKIP' }
            else { 'PASS' }
        Write-Output "$result $name"
        if ($result -in 'FAIL','MISSING') { $failed=$true }
    }
    if ($resourceSamples -lt 2 -or $fileSamples -lt 2) {
        Write-Output 'MISSING resource and file handle baseline or final sample'
        $failed=$true
    }
    if ($failed) { throw 'One or more Pi platform checks failed or were missing.' }
}
$proof=@{DataFormat=$DataFormat; Update=$UpdateMatrix}
if ($ExpectedSlot) { $proof.ExpectedSlot=$ExpectedSlot }
if ($ExpectedSentinel) { $proof.ExpectedSentinel=$ExpectedSentinel }
if ($PSBoundParameters.ContainsKey('ExpectedTryboot')) { $proof.ExpectedTryboot=$ExpectedTryboot }
function Invoke-Proof([string[]]$Paths) {
    $platformFailure=$null
    if ($Platform) {
        foreach ($path in $Paths) {
            try { Show-PlatformResults (Resolve-Path -LiteralPath $path).Path }
            catch { $platformFailure=$_ }
        }
    }
    $validation=$proof.Clone()
    if ($platformFailure) { $validation.Update=$false }
    if ($P1) {
        foreach ($path in $Paths) { Confirm-P1Capture $path }
    }
    & "$PSScriptRoot/verify-proof.ps1" -Capture $Paths @validation
    if ($platformFailure) { throw $platformFailure }
    if ($ReleaseManifest) {
        foreach ($path in $Paths) {
            & python "$PSScriptRoot/pi5-release-proof.py" $path $ReleaseManifest --slot $ExpectedSlot --tryboot $ExpectedTryboot --sentinel $ExpectedSentinel
            if ($LASTEXITCODE) { throw 'Pi release proof failed.' }
        }
    }
}
if ($Replay) {
    if ($BootDirectory -or $ApplyBootUpdate -or $Package -or $Capture) {
        throw '-Replay reads captures without opening UART or updating boot files.'
    }
    Invoke-Proof $Replay
    return
}
if (!$Capture) {
    $Capture=Join-Path $PSScriptRoot ('../build/pi5-hil/pi5-'+[DateTime]::UtcNow.ToString('yyyyMMddTHHmmssfffZ')+'.txt')
}
if ($ApplyBootUpdate -and !$BootDirectory) { throw '-ApplyBootUpdate requires -BootDirectory.' }
$fullPath=$ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Capture)
if (Test-Path -LiteralPath $fullPath) { throw "Capture already exists: $fullPath" }
$null=[IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($fullPath))
if ($BootDirectory) {
    $update=@{BootDirectory=$BootDirectory}
    if ($Package) { $update.Package=$Package }
    & "$PSScriptRoot/update-rpi5-boot.ps1" @update
    if (!$ApplyBootUpdate) { return }
    & "$PSScriptRoot/update-rpi5-boot.ps1" @update -Apply
    Write-Host 'Eject the boot drive, move it to the Pi, then boot the Pi with the UART attached.'
}
$serial=[IO.Ports.SerialPort]::new($Port,$Baud,[IO.Ports.Parity]::None,8,[IO.Ports.StopBits]::One)
$serial.Handshake=[IO.Ports.Handshake]::None
$serial.WriteTimeout=1000
$stream=$null
$log=$null
$prompt='(?m)^(?:> |user:[^\r\n$]*\$ )\z'
function Receive-Prompt([int]$Timeout,[string]$Expected) {
    $timer=[Diagnostics.Stopwatch]::StartNew()
    $transcript=[Text.StringBuilder]::new()
    while ($timer.Elapsed.TotalSeconds -lt $Timeout) {
        $text=$serial.ReadExisting()
        if ($text) {
            $log.Write($text)
            [Console]::Write($text)
            $null=$transcript.Append($text)
            if ($transcript.Length -gt 1048576) { throw 'UART step exceeded the capture limit.' }
            $current=$transcript.ToString() -replace '\x1b\[[0-?]*[ -/]*[@-~]',''
            if ($current -match '(?m)^(?:FATAL exception|CPU halted\.|Kernel panic)') {
                throw "Pi halted during the UART step. Capture saved at $fullPath."
            }
            if ($Expected -and $current -cmatch $Expected -and $current -match $prompt) { return $current }
            if (!$Expected -and $current -match $prompt) { return $current }
        }
        Start-Sleep -Milliseconds 15
    }
    throw "UART step timed out waiting for a prompt and '$Expected'. Capture saved at $fullPath."
}
function Invoke-Pi([string]$Command,[string]$Expected,[int]$Timeout=20) {
    foreach ($ch in $Command.ToCharArray()) {
        $serial.Write([string]$ch)
        Start-Sleep -Milliseconds 12
    }
    $serial.Write("`r")
    Receive-Prompt $Timeout $Expected
}
function Wait-Keyboard([string]$Expected) {
    $timer=[Diagnostics.Stopwatch]::StartNew()
    while ($timer.Elapsed.TotalSeconds -lt 60) {
        if ((Invoke-Pi 'usbkbd' '') -match $Expected) { return }
        Start-Sleep -Milliseconds 500
    }
    throw "Keyboard did not reach '$Expected'. Capture saved at $fullPath."
}
try {
    $stream=[IO.File]::Open($fullPath,[IO.FileMode]::CreateNew)
    $log=[IO.StreamWriter]::new($stream,[Text.UTF8Encoding]::new($false))
    $log.AutoFlush=$true
    $serial.Open()
    Write-Host "Listening on $Port at $Baud baud. Power on the Pi. Capture will be saved at $fullPath."
    $ready=Receive-Prompt 150 'OurOS: AArch64 kernel booted'
    if ($ready -match '(?m)^user:[^\r\n$]*\$ \z') { $null=Invoke-Pi 'exit' 'App resources restored' }
    $null=Invoke-Pi 'info' 'rpi5(?:-header)?'
    if ($Rp1MsiPreflight) {
        if ($ready -notmatch 'OurOS recovery monitor') {
            throw '-Rp1MsiPreflight requires a fresh recovery-monitor boot before storage initialization.'
        }
        foreach ($command in $preflight.Keys) {
            $reply=Invoke-Pi $command '' 45
            if ($reply -match 'restore unverified|claims retained') {
                throw "RP1 preflight did not restore hardware state. Capture saved at $fullPath."
            }
        }
    }
    if ($ready -match 'OurOS recovery monitor') {
        $null=Invoke-Pi 'storageinit' '/boot: FAT32' 40
        $null=Invoke-Pi 'datainit' '/data: (?:OurOS|OurFS v7)'
        $null=Invoke-Pi 'irqinit' 'GICv2 initialization: ok'
        $null=Invoke-Pi 'timerstart' 'Periodic physical timer started'
    }
    $null=Invoke-Pi 'bootslot' '(?m)^Mounted /boot partition=(?:1|4)\s'
    $v5='(?m)^bank=\d+ status=valid generation=\d+ matches_mounted=yes\s'
    $v7='(?m)^PASS: OurFS v7 inode reachability, extent ownership and allocation bitmap\.'
    $dataCheck=switch ($DataFormat) { 'v5' { $v5 }; 'v7' { $v7 }; default { "$v5|$v7" } }
    $null=Invoke-Pi 'fileinfo' 'Open files: 0/'
    if ($ReleaseManifest) { $null=Invoke-Pi 'resinfo' 'Resource claims:' }
    $null=Invoke-Pi 'datacheck' $dataCheck
    if ($ExpectedSentinel) {
        $null=Invoke-Pi 'cat /data/acceptance.txt' ('(?m)^'+[regex]::Escape($ExpectedSentinel)+'\s*$')
    }
    $null=Invoke-Pi 'storagetest' 'PASS: read-only storage' 40
    $null=Invoke-Pi 'pantest' 'PASS: PAN blocks EL1 reads and writes'
    if ($ReleaseManifest) {
        $null=Invoke-Pi 'usbkbd auto' 'USB keyboard console='
        Wait-Keyboard 'console=active port='
        Write-Host 'Unplug the direct USB keyboard now. Keep the boot USB drive connected.'
        Wait-Keyboard 'console=waiting on storage controller USB2 root port'
        Write-Host 'Reconnect the same keyboard, then wait for the typing prompt.'
        Wait-Keyboard 'console=active port='
        Write-Host 'On the Pi USB keyboard, type echo usb-keyboard-reconnected and press Enter.'
        $null=Receive-Prompt 90 '(?m)^usb-keyboard-reconnected\s*$'
    }
    $null=Invoke-Pi 'appshell' 'OurOS EL0 shell'
    if ($ReleaseManifest) {
        $null=Invoke-Pi "sha256 /boot/OUROS.IMG $releaseDigest" "(?m)^${releaseDigest}  /boot/OUROS\.IMG\s*$" 90
    }
    $null=Invoke-Pi 'run /boot/NSCHK.ELF' 'child exit=0' 30
    $null=Invoke-Pi 'contain --limit 256 80000 /boot /NSCHK.ELF limited' 'PASS: container quotas and inherited syscall filter.' 30
    $null=Invoke-Pi 'run /boot/FORKCHK.ELF' 'child exit=0' 30
    $null=Invoke-Pi 'exit' 'cleanup=restored'
    if ($P1) {
        foreach ($step in $p1Steps) {
            $timeout=if ($step.Timeout) { $step.Timeout } else { 20 }
            $response=Invoke-Pi $step.Command '' $timeout
            Confirm-P1Response $step $response
        }
    }
    if ($Platform) {
        $null=Invoke-Pi 'resinfo' 'Resource claims:'
        if ($Rp1BusTests) { $null=Invoke-Pi 'rp1businfo' 'RP1 bus tests require enabled nodes and validated live PCIe spans' }
        foreach ($command in $platformChecks.Keys) {
            # A full prompt is enough to defer verdicts to the replay classifier.
            $null=Invoke-Pi $command '' 45
            if ($command -eq 'btprobe') { $null=Invoke-Pi $command '' 45 }
        }
        $null=Invoke-Pi 'resinfo' 'Resource claims:'
    }
    $null=Invoke-Pi 'fileinfo' 'Open files: 0/'
    if ($ReleaseManifest) { $null=Invoke-Pi 'resinfo' 'Resource claims:' }
    $null=Invoke-Pi 'datacheck' $dataCheck
    if ($ExpectedSentinel) {
        $null=Invoke-Pi 'cat /data/acceptance.txt' ('(?m)^'+[regex]::Escape($ExpectedSentinel)+'\s*$')
    }
} finally {
    $serial.Dispose()
    if ($log) { $log.Dispose() }
    elseif ($stream) { $stream.Dispose() }
}
Invoke-Proof @($fullPath)
Write-Output "Verified UART capture: $fullPath"
