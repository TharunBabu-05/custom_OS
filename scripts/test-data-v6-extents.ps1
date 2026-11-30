[CmdletBinding()]
param([string]$HostCompiler)
$ErrorActionPreference='Stop'
. "$PSScriptRoot/data-backup.ps1"
. "$PSScriptRoot/disk-image-backups.ps1"
$root=Join-Path (Split-Path $PSScriptRoot -Parent) 'build'
$work=Get-ArtifactPath (Join-Path $root ('v6-extent-tests-'+[guid]::NewGuid().ToString('N'))) $root
$tool=Join-Path $PSScriptRoot 'data-v6-extents.ps1'
$image=Join-Path $work 'test.v6extents'
$tree=Join-Path $work 'tree'
$null=New-Item -ItemType Directory -Path $tree
$blockBytes=4096

function Assert([bool]$Ok,[string]$Message) { if (!$Ok) { throw $Message } }

function Read-BlockBytes([IO.Stream]$Stream,[long]$Offset,[int]$Count) {
    $bytes=New-Object byte[] $Count
    $Stream.Position=$Offset
    for ($at=0;$at -lt $Count;$at+=$n) {
        $n=$Stream.Read($bytes,$at,$Count-$at)
        Assert ($n -gt 0) 'Short read from test image'
    }
    return ,$bytes
}

function Write-BlockBytes([IO.Stream]$Stream,[long]$Offset,[byte[]]$Bytes) {
    $Stream.Position=$Offset
    $Stream.Write($Bytes,0,$Bytes.Length)
}

function Slot-Offset([int]$Generation) {
    (2+(($Generation-1)%4)*$slotBlocks)*$blockBytes
}

function Rewrite-Index([IO.Stream]$Stream,[long]$Offset,[byte[]]$Header,[byte[]]$Index) {
    $sha=[Security.Cryptography.SHA256]::Create()
    try {
        $sha.ComputeHash($Index).CopyTo($Header,32)
        $sha.ComputeHash($Header,0,64).CopyTo($Header,64)
        Write-BlockBytes $Stream ($Offset+$blockBytes) $Index
        Write-BlockBytes $Stream $Offset $Header
    } finally { $sha.Dispose() }
}

try {
    $backup=Join-Path $work 'legacy.bak'
    $directory=@{Slot=0;Name='projects';Directory=$true;Data=[byte[]]@()}
    $file=@{Parent=1;Name='keep.bin';Data=[byte[]](0,80,255,13,10)}
    $empty=@{Name='empty';Data=[byte[]]@()}
    foreach ($version in 4,5) {
        [IO.File]::WriteAllBytes($backup,(New-OurOSDataBackup -Version $version -Files @($directory,$file,$empty)))
        $old=Get-OurOSDataBackup $backup
        $next=& $tool -Image $image -Backup $backup -SizeGiB 3
        Assert ($next.Generation -eq $version-3 -and $next.Entries.Count -eq 3) 'Legacy commit differs'
        foreach ($entry in $old.Entries) {
            $actual=@($next.Entries | Where-Object Path -CEQ $entry.Path)
            Assert ($actual.Count -eq 1 -and $actual[0].Directory -eq $entry.Directory -and
                $actual[0].Bytes -eq $entry.Bytes) 'Legacy path, kind or length changed'
            if (!$entry.Directory) { Assert ($actual[0].SHA256 -ceq $entry.SHA256) 'Legacy file content changed' }
        }
    }
    $info=Get-Item -LiteralPath $image
    Assert ($info.Length -eq 3GB -and ($info.Attributes -band [IO.FileAttributes]::SparseFile)) 'Sparse capacity differs'

    $null=New-Item -ItemType Directory -Path (Join-Path $tree 'empty')
    foreach ($i in 1..130) { [IO.File]::WriteAllBytes((Join-Path $tree "node-$i"),[byte[]]@()) }
    $large=Join-Path $tree 'large.bin'
    $payloadSize=16MB+777
    $source=[IO.File]::Open($large,'CreateNew','Write','None')
    try {
        foreach ($offset in 0,(16MB-1),16MB,($payloadSize-1)) {
            $source.Position=$offset
            $source.WriteByte(0xa5)
        }
    } finally { $source.Dispose() }
    $digest=(Get-FileHash -LiteralPath $large).Hash.ToLowerInvariant()
    $next=& $tool -Image $image -Tree $tree
    $entry=$next.Entries | Where-Object Path -CEQ 'large.bin'
    Assert ($next.Generation -eq 3 -and $next.Entries.Count -eq 132 -and $entry.Extents -ge 2 -and
        $entry.Bytes -eq $payloadSize -and $entry.SHA256 -ceq $digest) 'Large tree or multi-extent file differs'

    $stream=[IO.File]::Open($image,'Open','ReadWrite','None')
    try {
        $super=Read-BlockBytes $stream 0 $blockBytes
        $slotBlocks=[BitConverter]::ToUInt32($super,24)
        $bitmapBytes=[BitConverter]::ToUInt32($super,28)
        $offset=Slot-Offset 3
        $head=Read-BlockBytes $stream $offset $blockBytes
        $body=Read-BlockBytes $stream ($offset+$blockBytes) ([BitConverter]::ToUInt32($head,16))
        # Forge an internally checksummed index with an impossible allocation.
        $body[0]=1
        Rewrite-Index $stream $offset $head $body
        $stream.Flush($true)
    } finally { $stream.Dispose() }
    Assert ((& $tool -Image $image).Generation -eq 2) 'Inconsistent bitmap did not fall back'

    # Wrap the ring using a small source tree.
    $small=Join-Path $work 'small'
    $null=New-Item -ItemType Directory -Path $small
    $smallFile=Join-Path $small 'one'
    foreach ($generation in 3..7) {
        [IO.File]::WriteAllText($smallFile,"generation $generation")
        $next=& $tool -Image $image -Tree $small
        Assert ($next.Generation -eq $generation -and $next.ValidGenerations -eq [Math]::Min($generation,4)) 'Slot wrap lost a complete generation'
    }

    # Move the only extent to the final volume block, above the 2 GiB boundary.
    $stream=[IO.File]::Open($image,'Open','ReadWrite','None')
    try {
        $offset=Slot-Offset 7
        $head=Read-BlockBytes $stream $offset $blockBytes
        $body=Read-BlockBytes $stream ($offset+$blockBytes) ([BitConverter]::ToUInt32($head,16))
        $extentOffset=$bitmapBytes+48+3
        $start=[long][BitConverter]::ToUInt64($body,$extentOffset)
        $last=[long][BitConverter]::ToUInt64($super,16)-1
        $bytes=Read-BlockBytes $stream ($start*$blockBytes) $blockBytes
        Write-BlockBytes $stream ($last*$blockBytes) $bytes
        [Array]::Clear($body,0,$bitmapBytes)
        $body[$bitmapBytes-1]=0x80
        [BitConverter]::GetBytes([uint64]$last).CopyTo($body,$extentOffset)
        Rewrite-Index $stream $offset $head $body
        $stream.Position=0
        $stream.WriteByte(0)
        $stream.Flush($true)
    } finally { $stream.Dispose() }
    $next=& $tool -Image $image
    Assert ($next.Generation -eq 7 -and $next.Superblocks -eq 1 -and $next.Entries[0].SHA256 -ceq
        (Get-FileHash -LiteralPath $smallFile).Hash.ToLowerInvariant()) 'Mirror or final-block read failed'

    $stream=[IO.File]::Open($image,'Open','ReadWrite','None')
    try {
        $stream.Position=$last*$blockBytes
        $stream.WriteByte(0)
        $stream.Flush($true)
    } finally { $stream.Dispose() }
    Assert ((& $tool -Image $image).Generation -eq 6) 'Damaged payload did not fall back'
    Assert ((& $tool -Image $image -Tree $small).Generation -eq 7) 'Could not recommit after fallback'

    $stream=[IO.File]::Open($image,'Open','ReadWrite','None')
    try {
        $stream.Position=(Slot-Offset 7)+64
        $value=$stream.ReadByte()
        $stream.Position=(Slot-Offset 7)+64
        $stream.WriteByte($value -bxor 0xff)
        $stream.Flush($true)
    } finally { $stream.Dispose() }
    $fallback=& $tool -Image $image
    $six=[Text.Encoding]::UTF8.GetBytes('generation 6')
    $sha=[Security.Cryptography.SHA256]::Create()
    try { $expected=[BitConverter]::ToString($sha.ComputeHash($six)).Replace('-','').ToLowerInvariant() }
    finally { $sha.Dispose() }
    Assert ($fallback.Generation -eq 6 -and $fallback.Entries[0].SHA256 -ceq $expected) 'Torn publication changed the prior tree'

    $stream=[IO.File]::Open($image,'Open','ReadWrite','None')
    try {
        $stream.Position=$blockBytes
        $stream.WriteByte(0)
        $stream.Flush($true)
    } finally { $stream.Dispose() }
    $rejected=$false
    try { $null=& $tool -Image $image }
    catch [FormatException] {
        if ($_.Exception.Message -ne 'Both extent superblocks are invalid') { throw }
        $rejected=$true
    }
    Assert $rejected 'The reader accepted two corrupt superblocks'

    Write-Output 'PASS: v4/v5 import, sparse 3 GiB image and final block, 132 nodes, multi-extent payload, mirror recovery, slot wrap and fallback.'
} finally {
    $resolved=Get-ArtifactPath $work $root
    Remove-Item -LiteralPath $resolved -Recurse -Force
}
