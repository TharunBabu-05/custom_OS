# Host-only extent checkpoints in regular sparse files under build/.
[CmdletBinding(DefaultParameterSetName='Inspect')]
param(
    [Parameter(Mandatory=$true)][string]$Image,
    [Parameter(Mandatory=$true,ParameterSetName='Tree')][string]$Tree,
    [Parameter(Mandatory=$true,ParameterSetName='Backup')][string]$Backup,
    [Parameter(Mandatory=$true,ParameterSetName='Disk')][switch]$Disk,
    [ValidateRange(2,64)][int]$SizeGiB=2
)
$ErrorActionPreference='Stop'
. "$PSScriptRoot/data-backup.ps1"
. "$PSScriptRoot/disk-image-backups.ps1"

$path=Get-ArtifactPath $Image (Join-Path (Split-Path $PSScriptRoot -Parent) 'build')
$extension=if ($Disk) { '.img' } else { '.v6extents' }
if ([IO.Path]::GetExtension($path) -ine $extension) { throw "Use a project-local build/*$extension file" }
$partitionOffset=0L
$blockBytes=4096
$slots=4
$indexBytes=2MB
$nodeLimit=4096
$extentBlocks=4096
$ascii=[Text.Encoding]::ASCII
$hash=[Security.Cryptography.SHA256]::Create()
$zero=New-Object byte[] $blockBytes

function Blocks-For([long]$Bytes) {
    [long][Math]::Ceiling($Bytes/$blockBytes)
}

function Read-Exact([IO.Stream]$Stream,[byte[]]$Buffer,[int]$Count) {
    for ($at=0;$at -lt $Count;) {
        $n=$Stream.Read($Buffer,$at,$Count-$at)
        if (!$n) { throw [IO.EndOfStreamException]::new('Short extent image or source read') }
        $at+=$n
    }
}

function Read-At([IO.Stream]$Stream,[long]$Offset,[int]$Count) {
    $bytes=New-Object byte[] $Count
    $Stream.Position=$partitionOffset+$Offset
    Read-Exact $Stream $bytes $Count
    return ,$bytes
}

function Equal-Bytes([byte[]]$Left,[byte[]]$Right) {
    [Convert]::ToBase64String($Left) -ceq [Convert]::ToBase64String($Right)
}

function Check([bool]$Valid,[string]$Message) {
    if (!$Valid) { throw [FormatException]::new($Message) }
}

function New-Super {
    $bytes=New-Object byte[] $blockBytes
    $ascii.GetBytes('OUROSE06').CopyTo($bytes,0)
    [BitConverter]::GetBytes([uint32]$blockBytes).CopyTo($bytes,8)
    [BitConverter]::GetBytes([uint32]$slots).CopyTo($bytes,12)
    [BitConverter]::GetBytes([uint64]$totalBlocks).CopyTo($bytes,16)
    [BitConverter]::GetBytes([uint32]$slotBlocks).CopyTo($bytes,24)
    [BitConverter]::GetBytes([uint32]$bitmapBytes).CopyTo($bytes,28)
    [BitConverter]::GetBytes([uint64]$dataFirst).CopyTo($bytes,32)
    $hash.ComputeHash($bytes,0,64).CopyTo($bytes,64)
    return ,$bytes
}

function New-Commit([long]$Generation,[byte[]]$Index,[int]$Nodes,[long]$Used) {
    $bytes=New-Object byte[] $blockBytes
    $ascii.GetBytes('OUROSX06').CopyTo($bytes,0)
    [BitConverter]::GetBytes([uint64]$Generation).CopyTo($bytes,8)
    [BitConverter]::GetBytes([uint32]$Index.Length).CopyTo($bytes,16)
    [BitConverter]::GetBytes([uint32]$Nodes).CopyTo($bytes,20)
    [BitConverter]::GetBytes([uint64]$Used).CopyTo($bytes,24)
    $hash.ComputeHash($Index).CopyTo($bytes,32)
    $hash.ComputeHash($bytes,0,64).CopyTo($bytes,64)
    return ,$bytes
}

function Test-PathShape([string]$Name) {
    Check ($Name -cmatch '\A[!-~]{1,249}\z' -and !$Name.Contains('\')) 'Invalid extent path bytes'
    foreach ($part in $Name.Split('/')) {
        Check ($part -and $part -cnotin '.','..' -and $part.Length -le 31) 'Invalid extent path component'
    }
}

function Check-Tree($Entries) {
    Check ($Entries.Count -le $nodeLimit) 'Extent index node limit exceeded'
    $names=[Collections.Generic.Dictionary[string,bool]]::new([StringComparer]::Ordinal)
    foreach ($entry in $Entries) {
        Test-PathShape $entry.Path
        Check (!$names.ContainsKey($entry.Path)) 'Duplicate extent path'
        $names.Add($entry.Path,$entry.Directory)
    }
    foreach ($name in $names.Keys) {
        $slash=$name.LastIndexOf('/')
        if ($slash -lt 0) { continue }
        $parent=$name.Substring(0,$slash)
        Check ($names.ContainsKey($parent) -and $names[$parent]) 'Missing extent parent directory'
    }
}

function Copy-ExtentData([IO.Stream]$ImageStream,$Entry,[IO.Stream]$Source) {
    $buffer=New-Object byte[] 65536
    $digest=[Security.Cryptography.SHA256]::Create()
    try {
        $remaining=[long]$Entry.Bytes
        foreach ($run in $Entry.Extents) {
            $ImageStream.Position=$partitionOffset+$run.Start*$blockBytes
            for ($length=[long]$run.Count*$blockBytes;$length -gt 0;$length-=$chunk) {
                $chunk=[int][Math]::Min($length,$buffer.Length)
                $used=[int][Math]::Min($remaining,$chunk)
                if ($null -ne $Source) {
                    Read-Exact $Source $buffer $used
                    [Array]::Clear($buffer,$used,$chunk-$used)
                    $ImageStream.Write($buffer,0,$chunk)
                } else {
                    Read-Exact $ImageStream $buffer $chunk
                    for ($i=$used;$i -lt $chunk;++$i) {
                        if ($buffer[$i]) { throw [FormatException]::new('Nonzero final extent padding') }
                    }
                }
                $null=$digest.TransformBlock($buffer,0,$used,$null,0)
                $remaining-=$used
            }
        }
        Check ($remaining -eq 0) 'Extents do not cover the file'
        $null=$digest.TransformFinalBlock([byte[]]@(),0,0)
        return ,$digest.Hash
    } finally { $digest.Dispose() }
}

function Get-Allocation($Entries) {
    $map=New-Object byte[] $bitmapBytes
    $used=0L
    $last=$dataFirst
    $seen=[Collections.Generic.HashSet[string]]::new()
    foreach ($run in @($Entries | ForEach-Object {
        if ($_.Extents.Count -and $null -ne $_.Digest) {
            $runs=($_.Extents | ForEach-Object { "$($_.Start)/$($_.Count)" }) -join ','
            $key="$($_.Bytes):$([Convert]::ToBase64String($_.Digest)):$runs"
            if ($_.SymbolicLink -or $seen.Add($key)) { $_.Extents }
        } else { $_.Extents }
    } | Sort-Object Start)) {
        Check ($run.Start -ge $last -and $run.Start -lt $totalBlocks -and
               $run.Count -gt 0 -and $run.Count -le ($totalBlocks-$run.Start)) 'Overlapping or out-of-bounds extents'
        $last=$run.Start+$run.Count
        $used+=$run.Count
        for ($block=$run.Start;$block -lt $last;) {
            $bit=[int]($block%8)
            $at=[int](($block-$bit)/8)
            $bits=[int][Math]::Min(8-$bit,$last-$block)
            $map[$at]=[byte]($map[$at] -bor (((1 -shl $bits)-1) -shl $bit))
            $block+=$bits
        }
    }
    [pscustomobject]@{Bitmap=$map;Used=$used}
}

function Read-Index([IO.Stream]$Stream,[byte[]]$Bytes,[uint32]$Nodes,[uint64]$Used,[uint64]$Generation) {
    $entries=[Collections.Generic.List[object]]::new()
    $inodes=[Collections.Generic.Dictionary[uint64,object]]::new()
    $at=$bitmapBytes
    for ($node=0;$node -lt $Nodes;++$node) {
        Check ($Bytes.Length-$at -ge 48) 'Short extent node'
        $nameBytes=[BitConverter]::ToUInt16($Bytes,$at)
        $kind=[BitConverter]::ToUInt16($Bytes,$at+2)
        $count=[BitConverter]::ToUInt32($Bytes,$at+4)
        $length=[BitConverter]::ToUInt64($Bytes,$at+8)
        $digest=[byte[]]$Bytes[($at+16)..($at+47)]
        $at+=48
        $inode=0L;$created=0L;$modified=0L;$uid=0;$gid=0
        $owned=$kind -band 0x4000
        Check (!$owned -or ($kind -band 0x8000)) 'Ownership requires inode metadata'
        $mode=if ($kind -eq 2) { 511 } else { 438 }
        if ($kind -band 0x8000) {
            $kind=$kind -band 0x3fff
            Check ($Bytes.Length-$at -ge 28) 'Short inode metadata'
            $inode=[BitConverter]::ToUInt64($Bytes,$at)
            $created=[BitConverter]::ToUInt64($Bytes,$at+8)
            $modified=[BitConverter]::ToUInt64($Bytes,$at+16)
            $mode=[BitConverter]::ToUInt16($Bytes,$at+24)
            Check ($inode -gt 0 -and $inode -le $Generation -and $mode -le 511 -and
                   [BitConverter]::ToUInt16($Bytes,$at+26) -eq 0) 'Invalid inode metadata'
            $at+=28
        }
        if ($owned) {
            Check ($Bytes.Length-$at -ge 8) 'Short inode ownership'
            $uid=[BitConverter]::ToUInt32($Bytes,$at)
            $gid=[BitConverter]::ToUInt32($Bytes,$at+4)
            $at+=8
        }
        Check ($nameBytes -gt 0 -and $nameBytes -le 249 -and $kind -in 1,2,3 -and
               ($kind -ne 3 -or ($inode -and $length -gt 0 -and $length -lt 256)) -and
               $length -le [uint64]($totalBlocks*$blockBytes) -and
               ($nameBytes+12L*$count) -le ($Bytes.Length-$at)) 'Invalid extent node bounds'
        for ($i=0;$i -lt $nameBytes;++$i) {
            if ($Bytes[$at+$i] -lt 33 -or $Bytes[$at+$i] -gt 126) {
                throw [FormatException]::new('Invalid encoded path')
            }
        }
        $name=$ascii.GetString($Bytes,$at,$nameBytes)
        $at+=$nameBytes
        $runs=[Collections.Generic.List[object]]::new()
        $fileBlocks=0L
        for ($i=0;$i -lt $count;++$i) {
            $start=[BitConverter]::ToUInt64($Bytes,$at)
            $blocks=[BitConverter]::ToUInt32($Bytes,$at+8)
            Check ($start -ge [uint64]$dataFirst -and $start -lt [uint64]$totalBlocks -and
                   $blocks -gt 0 -and $blocks -le $totalBlocks-$start) 'Extent outside the payload pool'
            $runs.Add([pscustomobject]@{Start=[long]$start;Count=[int]$blocks})
            $fileBlocks+=$blocks
            $at+=12
        }
        Check ($fileBlocks -eq (Blocks-For $length)) 'Incorrect extent coverage'
        if ($kind -eq 2) {
            Check (!$length -and !$count -and (Equal-Bytes $digest $zero[0..31])) 'Directory has file data'
        }
        $entry=[pscustomobject]@{Path=$name;Directory=($kind -eq 2);SymbolicLink=($kind -eq 3);
            Bytes=[long]$length;Digest=$digest;Extents=$runs;Inode=$inode;Mode=$mode;Created=$created;Modified=$modified;Uid=$uid;Gid=$gid}
        if ($inode -and $inodes.ContainsKey($inode)) {
            $first=$inodes[$inode]
            Check ($kind -ne 2 -and !$first.Directory -and $entry.SymbolicLink -eq $first.SymbolicLink -and
                $entry.Bytes -eq $first.Bytes -and $mode -eq $first.Mode -and $created -eq $first.Created -and
                $modified -eq $first.Modified -and $uid -eq $first.Uid -and $gid -eq $first.Gid -and (Equal-Bytes $digest $first.Digest) -and
                $runs.Count -eq $first.Extents.Count) 'Conflicting hard links'
            for ($i=0;$i -lt $runs.Count;++$i) {
                Check ($runs[$i].Start -eq $first.Extents[$i].Start -and $runs[$i].Count -eq $first.Extents[$i].Count) 'Conflicting hard link extents'
            }
        } elseif ($inode) { $inodes.Add($inode,$entry) }
        $entries.Add($entry)
    }
    Check ($at -eq $Bytes.Length) 'Trailing extent metadata'
    Check-Tree $entries
    $layout=Get-Allocation $entries
    $expected=New-Object byte[] $bitmapBytes
    [Array]::Copy($Bytes,$expected,$bitmapBytes)
    Check ($layout.Used -eq $Used -and (Equal-Bytes $layout.Bitmap $expected)) 'Allocation bitmap differs from the extent index'
    foreach ($entry in $entries) {
        if (!$entry.Directory) {
            Check (Equal-Bytes (Copy-ExtentData $Stream $entry $null) $entry.Digest) 'Extent file checksum mismatch'
        }
    }
    return ,$entries
}

function Read-Commits([IO.Stream]$Stream) {
    $super=New-Super
    $primary=Equal-Bytes (Read-At $Stream 0 $blockBytes) $super
    $mirror=Equal-Bytes (Read-At $Stream $blockBytes $blockBytes) $super
    Check ($primary -or $mirror) 'Both extent superblocks are invalid'
    $validSuperblocks=[int]$primary+[int]$mirror
    for ($slot=0;$slot -lt $slots;++$slot) {
        $offset=(2+$slot*$slotBlocks)*$blockBytes
        $head=Read-At $Stream $offset $blockBytes
        if ($ascii.GetString($head,0,8) -cne 'OUROSX06') { continue }
        $gen=[BitConverter]::ToUInt64($head,8)
        $size=[BitConverter]::ToUInt32($head,16)
        $nodes=[BitConverter]::ToUInt32($head,20)
        $used=[BitConverter]::ToUInt64($head,24)
        if (!$gen -or $gen -gt [long]::MaxValue -or ($gen-1)%$slots -ne $slot -or
            $size -lt $bitmapBytes -or $size -gt $bitmapBytes+$indexBytes -or $nodes -gt $nodeLimit -or
            !(Equal-Bytes ($hash.ComputeHash($head,0,64)) $head[64..95])) { continue }
        $body=Read-At $Stream ($offset+$blockBytes) $size
        if (!(Equal-Bytes (New-Commit $gen $body $nodes $used) $head)) { continue }
        try {
            $entries=Read-Index $Stream $body $nodes $used $gen
            [pscustomobject]@{Slot=$slot;Generation=[long]$gen;UsedBlocks=$used;Entries=$entries;Superblocks=$validSuperblocks}
        } catch [FormatException] {
            Write-Verbose "Rejected generation $gen. $($_.Exception.Message)"
        }
    }
}

function Get-Tree([IO.DirectoryInfo]$Directory,[string]$Prefix) {
    foreach ($node in Get-ChildItem -LiteralPath $Directory.FullName -Force | Sort-Object Name) {
        Check (!($node.Attributes -band [IO.FileAttributes]::ReparsePoint)) 'Extent import rejects reparse points'
        $name=$Prefix+$node.Name
        Test-PathShape $name
        if ($node.PSIsContainer) {
            [pscustomobject]@{Path=$name;Directory=$true;Bytes=0L;Source=$null;Digest=$null;Extents=@()}
            Get-Tree $node ($name+'/')
        } else {
            [pscustomobject]@{Path=$name;Directory=$false;Bytes=$node.Length;Source=$node.FullName;Digest=$null;Extents=@()}
        }
    }
}

function New-Index($Entries,$Map) {
    $memory=[IO.MemoryStream]::new()
    $writer=[IO.BinaryWriter]::new($memory)
    try {
        $writer.Write($Map.Bitmap)
        foreach ($entry in $Entries) {
            $writer.Write([uint16]$entry.Path.Length)
            $writer.Write([uint16]$(if ($entry.Directory) { 2 } else { 1 }))
            $writer.Write([uint32]$entry.Extents.Count)
            $writer.Write([uint64]$entry.Bytes)
            $writer.Write([byte[]]$entry.Digest)
            $writer.Write($ascii.GetBytes($entry.Path))
            foreach ($run in $entry.Extents) {
                $writer.Write([uint64]$run.Start)
                $writer.Write([uint32]$run.Count)
            }
        }
        return ,$memory.ToArray()
    } finally { $writer.Dispose() }
}

function Publish([IO.Stream]$Stream,$Entries,$Commits,[long]$Generation) {
    $slot=[int](($Generation-1)%$slots)
    $retained=@($Commits | Where-Object Slot -ne $slot)
    $occupied=@($retained | ForEach-Object {
        $_.Entries | ForEach-Object { $_.Extents }
    } | Sort-Object Start)
    $at=$dataFirst
    $blocked=0
    $indexLength=[long]$bitmapBytes
    foreach ($entry in $Entries) {
        $indexLength+=48+$entry.Path.Length
        $runs=[Collections.Generic.List[object]]::new()
        for ($left=Blocks-For $entry.Bytes;$left -gt 0;$left-=$count) {
            while ($blocked -lt $occupied.Count -and $occupied[$blocked].Start -le $at) {
                $at=[Math]::Max($at,$occupied[$blocked].Start+$occupied[$blocked].Count)
                ++$blocked
            }
            $end=if ($blocked -lt $occupied.Count) { $occupied[$blocked].Start } else { $totalBlocks }
            $count=[int][Math]::Min([Math]::Min($left,$end-$at),$extentBlocks)
            Check ($count -gt 0) 'Extent pool is full with retained generations'
            $runs.Add([pscustomobject]@{Start=$at;Count=$count})
            $at+=$count
            $indexLength+=12
            Check ($indexLength -le $bitmapBytes+$indexBytes) 'Extent metadata slot is full'
        }
        $entry.Extents=$runs
    }
    Check ($indexLength -le $bitmapBytes+$indexBytes) 'Extent metadata slot is full'
    $layout=Get-Allocation $Entries
    $offset=(2+$slot*$slotBlocks)*$blockBytes
    # Retire invalid generations before reusing any of their payload blocks.
    $protectedSlots=@($retained | ForEach-Object Slot)
    for ($oldSlot=0;$oldSlot -lt $slots;++$oldSlot) {
        if ($oldSlot -in $protectedSlots) { continue }
        $Stream.Position=(2+$oldSlot*$slotBlocks)*$blockBytes
        $Stream.Write($zero,0,$zero.Length)
    }
    $Stream.Flush($true)
    foreach ($entry in $Entries) {
        if ($entry.Directory) { $entry.Digest=[byte[]]$zero[0..31];continue }
        $source=if ($null -ne $entry.Source) {
            [IO.File]::Open($entry.Source,'Open','Read','Read')
        } else { [IO.MemoryStream]::new($legacy.Raw,$entry.Offset,[int]$entry.Bytes,$false) }
        try {
            Check ($source.Length -eq $entry.Bytes) 'Import source length changed'
            $entry.Digest=Copy-ExtentData $Stream $entry $source
        } finally { $source.Dispose() }
    }
    $Stream.Flush($true)
    $index=New-Index $Entries $layout
    Check ($index.Length -eq $indexLength) 'Extent index size differs from planned layout'
    $Stream.Position=$offset+$blockBytes
    $Stream.Write($index,0,$index.Length)
    $Stream.Flush($true)
    $head=New-Commit $Generation $index $Entries.Count $layout.Used
    $Stream.Position=$offset
    $Stream.Write($head,0,$head.Length)
    $Stream.Flush($true)
}

$stream=$null
$temporary=$null
try {
    $exists=Test-Path -LiteralPath $path
    $readOnly=$PSCmdlet.ParameterSetName -in 'Inspect','Disk'
    if (!$exists -and $readOnly) { throw 'Extent image does not exist' }
    $size=if ($exists) { (Get-Item -LiteralPath $path).Length } else { [long]$SizeGiB*1GB }
    if ($Disk) {
        $stream=[IO.File]::OpenRead($path)
        $mbr=Read-At $stream 0 512
        Check ($size%512 -eq 0 -and $mbr[510] -eq 0x55 -and $mbr[511] -eq 0xaa) 'Invalid extent disk MBR'
        $partitions=@()
        for ($i=446;$i -lt 510;$i+=16) {
            $type=$mbr[$i+4]
            $start=[long][BitConverter]::ToUInt32($mbr,$i+8)
            $length=[long][BitConverter]::ToUInt32($mbr,$i+12)
            if (!$type) {
                Check (!$start -and !$length) 'Invalid unused partition'
                continue
            }
            $end=$start+$length
            Check ($start -ge 2048 -and $length -gt 0 -and $end -le $size/512 -and $end -le [uint32]::MaxValue) 'Extent disk partition outside image'
            foreach ($other in $partitions) {
                Check ($end -le $other.Start -or $start -ge $other.End) 'Overlapping extent disk partitions'
            }
            $partitions+=@{Type=$type;Start=$start;End=$end;Length=$length}
        }
        $data=@($partitions | Where-Object { $_.Type -eq 0xda })
        Check ($data.Count -eq 1) 'Expected one OurOS data partition'
        $partitionOffset=$data[0].Start*512
        $size=$data[0].Length*512
    }
    Check ($size -ge 2GB -and $size -le 64GB -and $size%1GB -eq 0) 'Invalid extent image capacity'
    if ($PSBoundParameters.ContainsKey('SizeGiB')) {
        Check ($size -eq [long]$SizeGiB*1GB) 'Existing extent image capacity differs from SizeGiB'
    }
    $totalBlocks=Blocks-For $size
    $bitmapBytes=[int]($totalBlocks/8)
    $slotBlocks=1+(Blocks-For ($bitmapBytes+$indexBytes))
    $dataFirst=2+$slots*$slotBlocks
    $entries=@()
    if (!$readOnly) {
        if ($Backup) {
            $legacy=Get-OurOSDataBackup $Backup
            Check ($legacy.Version -in 4,5) 'Extent import accepts v4 and v5 backups'
            $entries=@($legacy.Entries | ForEach-Object {
                [pscustomobject]@{Path=$_.Path;Directory=$_.Directory;Bytes=$_.Bytes;Source=$null;
                                  Offset=$_.DataOffset;Digest=$null;Extents=@()}
            })
        } else {
            $directory=Get-Item -LiteralPath $Tree -Force
            Check ($directory.PSIsContainer -and !($directory.Attributes -band [IO.FileAttributes]::ReparsePoint)) 'Use a regular source directory'
            $prefix=$directory.FullName.TrimEnd('\')+'\'
            Check (!$path.StartsWith($prefix,[StringComparison]::OrdinalIgnoreCase)) 'Image must be outside the source tree'
            $entries=@(Get-Tree $directory '' | Select-Object -First ($nodeLimit+1))
        }
        Check-Tree $entries
    }
    if ($exists) {
        if (!$Disk) {
            $stream=if ($readOnly) { [IO.File]::OpenRead($path) } else { [IO.File]::Open($path,'Open','ReadWrite','None') }
            Check ($stream.Length -eq $size) 'Extent image length changed'
        }
        $commits=@(Read-Commits $stream | Sort-Object Generation -Descending)
        Check ($commits.Count -gt 0) 'No complete extent generation'
    } else {
        $temporary=$path+'.partial-'+[guid]::NewGuid().ToString('N')
        [IO.File]::Open($temporary,'CreateNew','Write','None').Dispose()
        & fsutil.exe sparse setflag $temporary
        if ($LASTEXITCODE -ne 0) { throw 'The image directory must support sparse files' }
        $stream=[IO.File]::Open($temporary,'Open','ReadWrite','None')
        $stream.SetLength($size)
        $super=New-Super
        $stream.Write($super,0,$super.Length)
        $stream.Write($super,0,$super.Length)
        $stream.Flush($true)
        $commits=@()
    }
    if (!$readOnly) {
        Check (!$commits.Count -or $commits[0].Generation -lt [long]::MaxValue) 'Extent generation exhausted'
        $generation=if ($commits.Count) { $commits[0].Generation+1L } else { 1L }
        Publish $stream $entries $commits $generation
        $commits=@(Read-Commits $stream | Sort-Object Generation -Descending)
        Check ($commits.Count -and $commits[0].Generation -eq $generation) 'Extent commit readback failed'
    }
    $stream.Dispose();$stream=$null
    if ($temporary) { [IO.File]::Move($temporary,$path);$temporary=$null }
    $latest=$commits[0]
    $endBlock=$dataFirst
    foreach ($commit in $commits) {
        foreach ($entry in $commit.Entries) {
            foreach ($run in $entry.Extents) { $endBlock=[Math]::Max($endBlock,$run.Start+$run.Count) }
        }
    }
    [pscustomobject]@{
        Version=6;Generation=$latest.Generation;ValidGenerations=$commits.Count;CapacityBytes=$size
        PartitionOffset=$partitionOffset;PopulatedBytes=$endBlock*$blockBytes;Superblocks=$latest.Superblocks
        UsedBlocks=$latest.UsedBlocks;Entries=@($latest.Entries | ForEach-Object {
            [pscustomobject]@{Path=$_.Path;Directory=$_.Directory;Bytes=$_.Bytes;Extents=$_.Extents.Count;
                SymbolicLink=$_.SymbolicLink;Inode=$_.Inode;Mode=$_.Mode;Uid=$_.Uid;Gid=$_.Gid;Created=$_.Created;Modified=$_.Modified;
                SHA256=$(if (!$_.Directory) { [BitConverter]::ToString($_.Digest).Replace('-','').ToLowerInvariant() })}
        })
    }
} finally {
    if ($stream) { $stream.Dispose() }
    if ($temporary -and (Test-Path -LiteralPath $temporary)) { Remove-Item -LiteralPath $temporary }
    $hash.Dispose()
}
