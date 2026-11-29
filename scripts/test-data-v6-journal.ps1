[CmdletBinding()]
param([string]$HostCompiler)
$ErrorActionPreference='Stop'
. "$PSScriptRoot/data-backup.ps1"
. "$PSScriptRoot/disk-image-backups.ps1"
$root=Join-Path (Split-Path $PSScriptRoot -Parent) 'build'
$work=Get-ArtifactPath (Join-Path $root ('v6-tests-'+[guid]::NewGuid().ToString('N'))) $root
$tool=Join-Path $PSScriptRoot 'data-v6-journal.ps1'
$image=Join-Path $work 'data.v6img'
$tree=Join-Path $work 'tree'
$null=New-Item -ItemType Directory -Path $tree

function Assert([bool]$Ok,[string]$Message) { if (!$Ok) { throw $Message } }

try {
    $backup=Join-Path $work 'source.bak'
    $dir=@{Slot=0;Name='projects';Directory=$true;Data=[byte[]]@()}
    $file=@{Parent=1;Name='keep.txt';Data=[Text.Encoding]::ASCII.GetBytes('legacy contents')}
    foreach ($version in 4,5) {
        [IO.File]::WriteAllBytes($backup,(New-OurOSDataBackup -Version $version -Files @($dir,$file)))
        $old=Get-OurOSDataBackup $backup
        $next=& $tool -Image $image -Backup $backup
        Assert ($next.Generation -eq $version-3 -and $next.Entries.Count -eq 2) 'Legacy migration generation or count differs'
        Assert ($next.Entries[0].Directory -and $next.Entries[1].Path -ceq $old.Entries[1].Path -and
            $next.Entries[1].SHA256 -ceq $old.Entries[1].SHA256) 'Legacy migration changed a path or file'
    }
    $null=New-Item -ItemType Directory -Path (Join-Path $tree 'empty')
    $larger=Join-Path $tree 'large.bin'
    $data=New-Object byte[] 262144
    $data[$data.Length-1]=17
    [IO.File]::WriteAllBytes($larger,$data)
    $digest=(Get-FileHash -LiteralPath $larger).Hash.ToLowerInvariant()
    $next=& $tool -Image $image -Tree $tree
    Assert ($next.Generation -eq 3 -and $next.Entries.Count -eq 2 -and $next.Entries[0].Directory -and
        $next.Entries[1].Bytes -eq 262144 -and $next.Entries[1].SHA256 -ceq $digest) 'Large file or empty directory mismatch'
    # Corrupt the newest payload and then interrupt publication of its replacement.
    $stream=[IO.File]::Open($image,'Open','ReadWrite','None')
    try { $stream.Position=2*4MB+1024;$stream.WriteByte(0xff);$stream.Flush($true) } finally { $stream.Dispose() }
    Assert ((& $tool -Image $image).Generation -eq 2) 'Damaged payload did not fall back'
    $next=& $tool -Image $image -Tree $tree
    Assert ($next.Generation -eq 3) 'Recovered generation could not be advanced'
    $stream=[IO.File]::Open($image,'Open','ReadWrite','None')
    try {
        $offset=2*4MB+512+64
        $stream.Position=$offset;$value=$stream.ReadByte()
        $stream.Position=$offset;$stream.WriteByte($value -bxor 0xff);$stream.Flush($true)
    }
    finally { $stream.Dispose() }
    Assert ((& $tool -Image $image).Generation -eq 2) 'Torn commit did not fall back'
    for ($generation=3;$generation -le 10;$generation++) {
        $next=& $tool -Image $image -Tree $tree
        Assert ($next.Generation -eq $generation) 'Slot wrap changed generation ordering'
    }
    Assert ((& $tool -Image $image).Generation -eq 10) 'Latest wrapped commit was not recovered'
    Write-Output 'PASS: v4 and v5 import, 256 KiB file, empty directory, damaged payload and torn commit recovery, and journal wrap.'
} finally {
    # $work was resolved and checked against build/ before creation.
    Remove-Item -LiteralPath $work -Recurse -Force
}
