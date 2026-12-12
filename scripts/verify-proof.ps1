[CmdletBinding()]
param(
    [string[]]$Capture,
    [switch]$All,
    [switch]$Update,
    [string]$Matrix,
    [ValidateSet('Auto','v5','v7')][string]$DataFormat='Auto',
    [ValidateSet('A','B')][string]$ExpectedSlot,
    [ValidateSet('0','1')][string]$ExpectedTryboot,
    [string]$ExpectedSentinel
)
$ErrorActionPreference = 'Stop'
if ($All -and $Capture) { throw 'Choose -All or -Capture.' }
if (!$Capture) {
    if ($DataFormat -ne 'Auto' -or $PSBoundParameters.ContainsKey('ExpectedTryboot') -or
        $ExpectedSlot -or $ExpectedSentinel -or $Matrix) {
        throw 'Replay expectations and custom matrices require -Capture.'
    }
    $options = @()
    if ($Update) { $options += '--update' }
    & python (Join-Path $PSScriptRoot 'proof-index.py') @options
    if ($LASTEXITCODE -ne 0) { throw 'Proof archive verification failed.' }
    return
}
if ($Update -and !$Matrix) { throw 'Capture replay updates require a custom -Matrix path.' }
if ($Update -and [IO.Path]::GetFullPath($Matrix) -eq
    [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '../proofs/README.md'))) {
    throw 'Use -All -Update to generate the archive matrix.'
}

function Read-Proof($Path) {
    $file = Get-Item -LiteralPath $Path
    $assertions = [Collections.Generic.List[string]]::new()
    $issues = [Collections.Generic.List[string]]::new()
    $boot = $false
    $board = $false
    $cleanup = 0
    $fileSamples = 0
    $claims = [Collections.Generic.List[string]]::new()
    $owners = [Collections.Generic.List[string]]::new()
    $ownerBaseline = $null
    $idlePages = [Collections.Generic.List[string]]::new()
    $claimSamples = 0
    $pageSamples = 0
    $poolSamples = 0
    $mounted = $null
    $confirmed = 0
    $v7Checks = 0
    $firmwareSlot = 'unavailable'
    $mountedSlot = 'unavailable'
    $tryboot = 'unavailable'
    $sentinelChecks = 0
    $readingSentinel = $false
    $number = 0
    foreach ($raw in [IO.File]::ReadLines($file.FullName)) {
        ++$number
        $line = ($raw -replace '\x1b\[[0-?]*[ -/]*[@-~]', '').Trim()
        if ($line -match '^(?:>|user:[^$]*\$)\s*(.*)$') {
            $command = $Matches[1]
            $readingSentinel = $ExpectedSentinel -and $command -eq 'cat /data/acceptance.txt'
            if ($command -match '^(?:poweroff|reboot|smpstart|smpstop|storageinit|storageoff|ethup|ethdown|smpirq)\b') {
                $claims.Clear()
                $idlePages.Clear()
                $ownerBaseline = $null
            }
            $owners.Clear()
            continue
        }
        if ($line -eq 'OurOS: AArch64 kernel booted') {
            if ($null -ne $mounted) { $issues.Add("line ${number}: reboot before the previous /data bank was confirmed") }
            $boot = $true
            $claims.Clear()
            $idlePages.Clear()
            $owners.Clear()
            $ownerBaseline = $null
            $mounted = $null
            $firmwareSlot = $mountedSlot = $tryboot = 'unavailable'
            $sentinelChecks = 0
            $readingSentinel = $false
        }
        if ($readingSentinel -and $line) {
            if ($line -ceq $ExpectedSentinel) { ++$sentinelChecks }
            else { $issues.Add("line ${number}: /data sentinel content differs") }
            $readingSentinel = $false
        }
        if ($line -match '^Firmware boot partition=(\d+)(?: tryboot=([01]))?$') {
            $firmwareSlot = $Matches[1]
            if ($Matches[2]) { $tryboot = $Matches[2] }
        }
        if ($line -match '^Mounted /boot partition=(\d+)\b') { $mountedSlot = $Matches[1] }
        if ($line -eq 'PASS: OurFS v7 inode reachability, extent ownership and allocation bitmap.') { ++$v7Checks }
        if ($line -match '^Data check (?:failed|unavailable)\b') { $issues.Add("line ${number}: $line") }
        if ($line -match '^Board=rpi5(?:-header)? entered EL[12] running EL1\b') { $board = $true }
        if ($line -match '^PASS:\s+(\S.*)$') { $assertions.Add($Matches[1]) }
        if ($line -match '^(?:FAIL:|FATAL\b|PANIC\b|Kernel panic\b|Serial receive error\b|Unknown command\.|App load failed:|shell: (?:unknown command|input rejected)|child exit=[1-9]\d*\b)') {
            $issues.Add("line ${number}: $line")
        }
        if ($line -match '\bcleanup=(\w+)') {
            if ($Matches[1] -in 'restored','ok') { ++$cleanup }
            else { $issues.Add("line ${number}: cleanup=$($Matches[1])") }
        } elseif ($line -eq 'App resources restored; monitor ready.') { ++$cleanup }
        if ($line -match '^Open files: (\d+)/(\d+)') {
            ++$fileSamples
            if ([int]$Matches[1] -ne 0) { $issues.Add("line ${number}: open file handles remain") }
        }
        if ($line -match '^owner=\S+ kind=\S+ .+') { $owners.Add($line) }
        if ($line -match '^Resource claims: (\d+)/(\d+)') {
            ++$claimSamples
            $sample = $Matches[0]
            if ($claims.Count -and $claims[0] -ne $sample) { $issues.Add("line ${number}: resource claims changed since the last baseline") }
            if ($owners.Count) {
                if ($owners.Count -ne [int]$Matches[1]) { $issues.Add("line ${number}: resource claim entries disagree with the total") }
                $signature = ($owners | Sort-Object -CaseSensitive) -join "`n"
                if ($null -ne $ownerBaseline -and $ownerBaseline -cne $signature) {
                    $issues.Add("line ${number}: resource claim entries changed since the last baseline")
                }
                $ownerBaseline = $signature
            }
            $owners.Clear()
            $claims.Add($sample)
        }
        if ($line -match '^EL0 pool WB .* pages=(\d+) free=(\d+)') {
            ++$poolSamples
            if ($Matches[1] -ne $Matches[2]) { $issues.Add("line ${number}: EL0 backing pages remain allocated") }
        }
        if ($line -match '^managed_pages=(\d+) free_pages=(\d+) allocated_pages=(\d+)') {
            ++$pageSamples
            $sample = $Matches[0]
            if ($idlePages.Count -and $idlePages[0] -ne $sample) { $issues.Add("line ${number}: physical page count changed since the last baseline") }
            $idlePages.Add($sample)
        }
        if ($line -match '^Mounted /data bank=(\d+) generation=(\d+)') {
            if ($null -ne $mounted) { $issues.Add("line ${number}: earlier /data mount has no matching valid bank") }
            $mounted = "$($Matches[1]):$($Matches[2])"
        }
        if ($line -match '^bank=(\d+) status=valid generation=(\d+) matches_mounted=yes') {
            if ($mounted -ne "$($Matches[1]):$($Matches[2])") { $issues.Add("line ${number}: /data bank disagrees with mount") }
            else { ++$confirmed }
            $mounted = $null
        }
    }
    if ($null -ne $mounted) { $issues.Add('final /data mount has no matching valid bank') }
    if (!$boot -or !$board) { $issues.Add('missing OurOS Raspberry Pi 5 boot identity') }
    if (!$assertions.Count) { $issues.Add('no PASS assertions found') }
    if ($DataFormat -eq 'v5' -and (!$confirmed -or $v7Checks)) { $issues.Add('expected v5 bank checks') }
    if ($DataFormat -eq 'v7' -and (!$v7Checks -or $confirmed)) { $issues.Add('expected v7 inode, extent and bitmap checks') }
    if ($ExpectedSlot) {
        $partition = if ($ExpectedSlot -eq 'A') { '1' } else { '4' }
        if ($firmwareSlot -ne $partition -or $mountedSlot -ne $partition) {
            $issues.Add("expected firmware and /boot partition $partition, observed $firmwareSlot and $mountedSlot")
        }
    }
    if ($ExpectedTryboot -ne '' -and $tryboot -ne $ExpectedTryboot) {
        $issues.Add("expected tryboot=$ExpectedTryboot, observed $tryboot")
    }
    if ($ExpectedSentinel -and !$sentinelChecks) { $issues.Add('missing /data acceptance sentinel check') }
    [pscustomobject]@{
        File = $file
        Hash = (Get-FileHash -LiteralPath $file.FullName).Hash.ToLowerInvariant()
        Assertions = $assertions
        Cleanup = $cleanup
        Files = $fileSamples
        Claims = $claimSamples
        Pages = $pageSamples
        Pool = $poolSamples
        Data = $confirmed + $v7Checks
        V5Checks = $confirmed
        V7Checks = $v7Checks
        FirmwareSlot = $firmwareSlot
        MountedSlot = $mountedSlot
        Tryboot = $tryboot
        Issues = $issues
    }
}

function Escape-Cell([string]$Text) {
    [Net.WebUtility]::HtmlEncode($Text).Replace('|', '&#124;')
}

$results = @($Capture | ForEach-Object { Read-Proof $_ })
foreach ($result in $results) {
    Write-Host "$($result.File.Name) has $($result.Assertions.Count) PASS lines, $($result.Data) matching data checkpoints and $($result.Issues.Count) issues."
    Write-Host "Firmware partition=$($result.FirmwareSlot) tryboot=$($result.Tryboot); mounted /boot partition=$($result.MountedSlot); v5=$($result.V5Checks) v7=$($result.V7Checks)"
    foreach ($issue in $result.Issues) { Write-Warning $issue }
}
if (@($results | Where-Object { $_.Issues.Count }).Count) { throw 'One or more proof captures failed verification.' }
if (!$Update) { return }

$matrixPath = (Get-Item -LiteralPath $Matrix).FullName
$existing = [IO.File]::ReadAllText($matrixPath)
$newline = if ($existing.Contains("`r`n")) { "`r`n" } else { "`n" }
$begin = '<!-- verify-proof:begin -->'
$end = '<!-- verify-proof:end -->'
$rows = @($begin, '## Capture verification matrix', '',
    'Counts describe diagnostics present in the supplied transcripts. Zero means the capture has no matching sample.',
    '', '| Capture | PASS | Cleanup | File handles | Claims | PMM | EL0 pools | Data checkpoints |',
    '| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |')
foreach ($result in $results) {
    $name = Escape-Cell $result.File.Name
    $rows += "| $name | $($result.Assertions.Count) | $($result.Cleanup) | $($result.Files) | $($result.Claims) | $($result.Pages) | $($result.Pool) | $($result.Data) |"
}
foreach ($result in $results) {
    $rows += '', "### $(Escape-Cell $result.File.Name)", '', "SHA-256 ``$($result.Hash)``", ''
    $rows += @($result.Assertions | ForEach-Object { "- $(Escape-Cell $_)" })
}
$rows += $end
$generated = $rows -join $newline
$block = '(?s)' + [regex]::Escape($begin) + '.*?' + [regex]::Escape($end)
$matchesFound = [regex]::Matches($existing,$block)
if ($matchesFound.Count -gt 1) { throw 'The proof README contains duplicate matrix markers.' }
if ($matchesFound.Count) {
    $match = $matchesFound[0]
    $updated = $existing.Remove($match.Index,$match.Length).Insert($match.Index,$generated)
} elseif ($existing.Contains($begin) -or $existing.Contains($end)) {
    throw 'The proof README contains an incomplete matrix marker.'
} else {
    $updated = $existing.TrimEnd() + $newline + $newline + $generated + $newline
}
if ($updated -cne $existing) { [IO.File]::WriteAllText($matrixPath,$updated,[Text.UTF8Encoding]::new($false)) }
