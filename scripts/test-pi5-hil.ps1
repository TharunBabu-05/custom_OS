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
    [string[]]$Replay,
    [switch]$ApplyBootUpdate,
    [switch]$UpdateMatrix
)
$ErrorActionPreference='Stop'
$proof=@{DataFormat=$DataFormat; Update=$UpdateMatrix}
if ($ExpectedSlot) { $proof.ExpectedSlot=$ExpectedSlot }
if ($ExpectedSentinel) { $proof.ExpectedSentinel=$ExpectedSentinel }
if ($PSBoundParameters.ContainsKey('ExpectedTryboot')) { $proof.ExpectedTryboot=$ExpectedTryboot }
if ($Replay) {
    if ($BootDirectory -or $ApplyBootUpdate -or $Package -or $Capture) {
        throw '-Replay reads captures without opening UART or updating boot files.'
    }
    & "$PSScriptRoot/verify-proof.ps1" -Capture $Replay @proof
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
try {
    $stream=[IO.File]::Open($fullPath,[IO.FileMode]::CreateNew)
    $log=[IO.StreamWriter]::new($stream,[Text.UTF8Encoding]::new($false))
    $log.AutoFlush=$true
    $serial.Open()
    $ready=Receive-Prompt 150 'OurOS: AArch64 kernel booted'
    if ($ready -match '(?m)^user:[^\r\n$]*\$ \z') { $null=Invoke-Pi 'exit' 'App resources restored' }
    $null=Invoke-Pi 'info' 'rpi5(?:-header)?'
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
    $null=Invoke-Pi 'datacheck' $dataCheck
    if ($ExpectedSentinel) {
        $null=Invoke-Pi 'cat /data/acceptance.txt' ('(?m)^'+[regex]::Escape($ExpectedSentinel)+'\s*$')
    }
    $null=Invoke-Pi 'storagetest' 'PASS: read-only storage' 40
    $null=Invoke-Pi 'pantest' 'PASS: PAN blocks EL1 reads and writes'
    $null=Invoke-Pi 'appshell' 'OurOS EL0 shell'
    $null=Invoke-Pi 'run /boot/NSCHK.ELF' 'child exit=0' 30
    $null=Invoke-Pi 'contain --limit 256 80000 /boot /NSCHK.ELF limited' 'PASS: container quotas and inherited syscall filter.' 30
    $null=Invoke-Pi 'run /boot/FORKCHK.ELF' 'child exit=0' 30
    $null=Invoke-Pi 'exit' 'cleanup=restored'
    $null=Invoke-Pi 'fileinfo' 'Open files: 0/'
    $null=Invoke-Pi 'datacheck' $dataCheck
    if ($ExpectedSentinel) {
        $null=Invoke-Pi 'cat /data/acceptance.txt' ('(?m)^'+[regex]::Escape($ExpectedSentinel)+'\s*$')
    }
} finally {
    $serial.Dispose()
    if ($log) { $log.Dispose() }
    elseif ($stream) { $stream.Dispose() }
}
& "$PSScriptRoot/verify-proof.ps1" -Capture $fullPath @proof
Write-Output "Verified UART capture: $fullPath"
