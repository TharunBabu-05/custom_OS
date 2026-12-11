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
} finally {
    [IO.File]::Delete($scratch)
}
Write-Output 'PASS: saved v5 proof and generated v7 boot, format, slot and sentinel assertions.'
