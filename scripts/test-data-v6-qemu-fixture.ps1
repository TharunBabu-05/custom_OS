# Build a regular scratch disk from a boot image and host tool commits.
. "$PSScriptRoot/disk-image-backups.ps1"

function Read-V6FixtureBytes([IO.Stream]$Stream,[long]$Offset,[int]$Length) {
    $bytes=New-Object byte[] $Length
    $Stream.Position=$Offset
    for ($at=0;$at -lt $bytes.Length;$at+=$n) {
        $n=$Stream.Read($bytes,$at,$bytes.Length-$at)
        if (!$n) { throw 'Short extent fixture read' }
    }
    return ,$bytes
}

function Write-V6FixtureCheckpoint([IO.Stream]$Stream,[long]$Offset,[byte[]]$Header,[byte[]]$Index) {
    [BitConverter]::GetBytes([uint32]$Index.Length).CopyTo($Header,16)
    $sha=[Security.Cryptography.SHA256]::Create()
    try {
        $sha.ComputeHash($Index).CopyTo($Header,32)
        $sha.ComputeHash($Header,0,64).CopyTo($Header,64)
    } finally { $sha.Dispose() }
    $Stream.Position=$Offset
    $Stream.Write($Header,0,$Header.Length)
    $Stream.Write($Index,0,$Index.Length)
}

function New-ExtentDiskFixture([string]$Source,[string]$Work) {
    $tree=Join-Path $Work 'tree'
    $docs=Join-Path $tree 'docs'
    $null=New-Item -ItemType Directory -Path $docs
    $version=Join-Path $docs 'version.txt'
    $extents=Join-Path $Work 'data.v6extents'
    $tool=Join-Path $PSScriptRoot 'data-v6-extents.ps1'
    $encoding=[Text.Encoding]::ASCII
    [IO.File]::WriteAllText($version,"previous-generation`n",$encoding)
    $first=& $tool -Image $extents -Tree $tree -SizeGiB 3
    [IO.File]::WriteAllText($version,"current-generation`n",$encoding)
    $large='X'*69992+'extent-end'
    [IO.File]::WriteAllText((Join-Path $docs 'large'),"$large`n",$encoding)
    $nodes=Join-Path $docs 'nodes'
    $null=New-Item -ItemType Directory -Path $nodes
    foreach ($n in 1..40) { [IO.File]::WriteAllBytes((Join-Path $nodes ('entry-{0:d2}' -f $n)),[byte[]]@()) }
    $second=& $tool -Image $extents -Tree $tree
    $third=& $tool -Image $extents -Tree $tree

    # Split off the final logical block of the newest large file and move it
    # to the last physical block. Rehash the checkpoint so both readers can
    # independently validate offsets above the signed 32-bit byte boundary.
    $data=[IO.File]::Open($extents,'Open','ReadWrite','None')
    try {
        $super=Read-V6FixtureBytes $data 0 4096
        $slotBlocks=[BitConverter]::ToUInt32($super,24)
        $bitmapBytes=[BitConverter]::ToUInt32($super,28)
        $dataFirst=[BitConverter]::ToUInt64($super,32)
        $last=[long][BitConverter]::ToUInt64($super,16)-1
        $slot=(2+$slotBlocks)*4096L
        $head=Read-V6FixtureBytes $data $slot 4096
        $body=Read-V6FixtureBytes $data ($slot+4096) ([BitConverter]::ToUInt32($head,16))
        $at=$bitmapBytes
        while ($at -lt $body.Length) {
            $nameBytes=[BitConverter]::ToUInt16($body,$at)
            $runCount=[BitConverter]::ToUInt32($body,$at+4)
            if ($encoding.GetString($body,$at+48,$nameBytes) -ceq 'docs/large') { break }
            $at+=48+$nameBytes+12*$runCount
        }
        if ($at -ge $body.Length -or $runCount -ne 1) { throw 'Unexpected fixture extent layout' }
        $run=$at+48+$nameBytes
        $start=[long][BitConverter]::ToUInt64($body,$run)
        $blocks=[BitConverter]::ToUInt32($body,$run+8)
        $moved=$start+$blocks-1
        $tail=Read-V6FixtureBytes $data ($moved*4096) 4096
        $data.Position=$last*4096;$data.Write($tail,0,$tail.Length)
        $bit=[int]($moved%8);$b=[int](($moved-$bit)/8)
        $body[$b]=[byte]($body[$b] -bxor (1 -shl $bit))
        $body[$bitmapBytes-1]=$body[$bitmapBytes-1] -bor 0x80
        $newBody=New-Object byte[] ($body.Length+12)
        [Array]::Copy($body,$newBody,$run+12)
        [Array]::Copy($body,$run+12,$newBody,$run+24,$body.Length-($run+12))
        [BitConverter]::GetBytes([uint32]2).CopyTo($newBody,$at+4)
        [BitConverter]::GetBytes([uint32]($blocks-1)).CopyTo($newBody,$run+8)
        [BitConverter]::GetBytes([uint64]$last).CopyTo($newBody,$run+12)
        [BitConverter]::GetBytes([uint32]1).CopyTo($newBody,$run+20)
        Write-V6FixtureCheckpoint $data $slot $head $newBody

        # A checksum alone must not allow the newest checkpoint to claim a
        # reserved block or an allocation missing from its extent records.
        $next=$slot+$slotBlocks*4096L
        $head=Read-V6FixtureBytes $data $next 4096
        $body=Read-V6FixtureBytes $data ($next+4096) ([BitConverter]::ToUInt32($head,16))
        $body[0]=1
        Write-V6FixtureCheckpoint $data $next $head $body
        $data.Flush($true)
    } finally { $data.Dispose() }
    $verified=& $tool -Image $extents
    if ($verified.Generation -ne 2 -or ($verified.Entries | Where-Object Path -CEQ 'docs/large').Extents -ne 2) {
        throw 'Host tool rejected the fragmented fixture'
    }

    $image=Join-Path $Work 'disk.img'
    [IO.File]::Open($image,'CreateNew','Write','None').Dispose()
    & fsutil.exe sparse setflag $image
    if ($LASTEXITCODE -ne 0) { throw 'Fixture disk requires sparse file support' }
    $boot=[IO.File]::OpenRead($Source)
    try {
        $disk=[IO.File]::Open($image,'Open','ReadWrite','None')
        try {
            $mbr=Read-V6FixtureBytes $boot 0 512
            if ($mbr[466] -ne 0xda) { throw 'Expected the OurOS partition in the second MBR entry' }
            $offset=[long][BitConverter]::ToUInt32($mbr,470)*512
            [BitConverter]::GetBytes([uint32](3GB/512)).CopyTo($mbr,474)
            $disk.SetLength($offset+3GB)
            $disk.Write($mbr,0,$mbr.Length)
            $buffer=New-Object byte[] 65536
            for ($left=$offset-512;$left -gt 0;$left-=$count) {
                $count=$boot.Read($buffer,0,[int][Math]::Min($left,$buffer.Length))
                if (!$count) { throw 'Short boot partition' }
                $disk.Write($buffer,0,$count)
            }
            $data=[IO.File]::OpenRead($extents)
            try {
                # First-fit puts the original snapshots in one prefix.
                $blocks=$dataFirst+$first.UsedBlocks+$second.UsedBlocks+$third.UsedBlocks
                $prefix=Read-V6FixtureBytes $data 0 ([int]($blocks*4096))
                $disk.Write($prefix,0,$prefix.Length)
                $disk.Position=$offset+$last*4096
                $disk.Write($tail,0,$tail.Length)
            } finally { $data.Dispose() }
            $disk.Flush($true)
        } finally { $disk.Dispose() }
    } finally { $boot.Dispose() }
    [pscustomobject]@{Disk=$image;DataOffset=$offset;TailOffset=$offset+$last*4096;Large=$large}
}

function Read-ExtentDiskFixture($Fixture,[string]$Work) {
    $path=Join-Path $Work 'readback.v6extents'
    [IO.File]::Open($path,'CreateNew','Write','None').Dispose()
    & fsutil.exe sparse setflag $path
    if ($LASTEXITCODE -ne 0) { throw 'Fixture readback requires sparse file support' }
    $source=[IO.File]::OpenRead($Fixture.Disk)
    try {
        $out=[IO.File]::Open($path,'Open','ReadWrite','None')
        try {
            $out.SetLength($source.Length-$Fixture.DataOffset)
            # This fixture allocates from the low prefix and its one high block.
            $bytes=Read-V6FixtureBytes $source $Fixture.DataOffset 16MB
            $out.Write($bytes,0,$bytes.Length)
            $bytes=Read-V6FixtureBytes $source $Fixture.TailOffset 4096
            $out.Position=$Fixture.TailOffset-$Fixture.DataOffset
            $out.Write($bytes,0,$bytes.Length)
        } finally { $out.Dispose() }
    } finally { $source.Dispose() }
    & "$PSScriptRoot/data-v6-extents.ps1" -Image $path
}
