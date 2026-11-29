# Standalone data partition prototype for regular files under build/. The Pi
# kernel still mounts v1 through v5. This command never opens a physical disk.
[CmdletBinding(DefaultParameterSetName='Inspect')]
param(
    [Parameter(Mandatory=$true)][string]$Image,
    [Parameter(Mandatory=$true,ParameterSetName='Backup')][string]$Backup,
    [Parameter(Mandatory=$true,ParameterSetName='Tree')][string]$Tree
)
$ErrorActionPreference='Stop'
. "$PSScriptRoot/data-backup.ps1"
. "$PSScriptRoot/disk-image-backups.ps1"

$root=Split-Path $PSScriptRoot -Parent
$path=Get-ArtifactPath $Image (Join-Path $root 'build')
if ([IO.Path]::GetExtension($path) -ine '.v6img') { throw 'Use a regular build/*.v6img file' }
$sectorBytes=512
$slotBytes=4MB
$slots=8
$volumeBytes=$sectorBytes+$slots*$slotBytes
$maxNodes=128
$fileLimit=256KB
$ascii=[Text.Encoding]::ASCII
$hash=[Security.Cryptography.SHA256]::Create()

function Read-Range([IO.FileStream]$Stream,[long]$Offset,[int]$Count) {
    $bytes=New-Object byte[] $Count
    $Stream.Position=$Offset
    for ($at=0;$at -lt $Count;) {
        $n=$Stream.Read($bytes,$at,$Count-$at)
        if (!$n) { throw 'Short journal image read' }
        $at+=$n
    }
    return ,$bytes
}

function Test-Digest([byte[]]$Bytes,[int]$Start,[int]$Count,[byte[]]$Expected) {
    return [Convert]::ToBase64String($hash.ComputeHash($Bytes,$Start,$Count)) -ceq [Convert]::ToBase64String($Expected)
}

function Read-Snapshot([byte[]]$Body) {
    $nodes=New-Object 'Collections.Generic.Dictionary[string,object]' ([StringComparer]::Ordinal)
    $at=0
    while ($at -lt $Body.Length) {
        if ($nodes.Count -ge $maxNodes -or ($Body.Length-$at) -lt 8) { throw 'Invalid journal node count or record' }
        $nameBytes=[BitConverter]::ToUInt16($Body,$at)
        $kind=[BitConverter]::ToUInt16($Body,$at+2)
        $size=[BitConverter]::ToUInt32($Body,$at+4)
        $at+=8
        if (!$nameBytes -or $nameBytes -gt 249 -or $kind -notin 1,2 -or
            $size -gt $fileLimit -or ($kind -eq 2 -and $size) -or $nameBytes+$size -gt $Body.Length-$at) {
            throw 'Invalid journal record bounds'
        }
        for ($i=$at;$i -lt $at+$nameBytes;$i++) {
            if ($Body[$i] -lt 33 -or $Body[$i] -gt 126 -or $Body[$i] -eq 92) { throw 'Invalid journal path bytes' }
        }
        $name=$ascii.GetString($Body,$at,$nameBytes)
        foreach ($part in $name.Split('/')) {
            if (!$part -or $part -in '.', '..' -or $part.Length -gt 31) { throw 'Invalid journal path component' }
        }
        if ($nodes.ContainsKey($name)) { throw 'Duplicate journal path' }
        $at+=$nameBytes
        $digest=if ($kind -eq 1) { [BitConverter]::ToString($hash.ComputeHash($Body,$at,[int]$size)).Replace('-','').ToLowerInvariant() }
        $nodes.Add($name,[pscustomobject]@{Path=$name;Directory=($kind -eq 2);Bytes=$size;SHA256=$digest})
        $at+=[int]$size
    }
    foreach ($name in $nodes.Keys) {
        $slash=$name.LastIndexOf('/')
        if ($slash -lt 0) { continue }
        $parent=$name.Substring(0,$slash)
        if (!$nodes.ContainsKey($parent) -or !$nodes[$parent].Directory) { throw 'Missing journal parent directory' }
    }
    return @($nodes.Values | Sort-Object Path)
}

function Write-Node([IO.BinaryWriter]$Writer,[string]$Name,[bool]$Directory,[byte[]]$Bytes,[int]$Offset,[int]$Length) {
    if ($Name -cnotmatch '^[!-~]{1,249}$' -or $Length -gt $fileLimit -or
        $Writer.BaseStream.Length+8+$Name.Length+$Length -gt $slotBytes-$sectorBytes) { throw 'Snapshot exceeds journal bounds' }
    $Writer.Write([uint16]$Name.Length)
    $Writer.Write([uint16]$(if ($Directory) { 2 } else { 1 }))
    $Writer.Write([uint32]$Length)
    $Writer.Write($ascii.GetBytes($Name))
    if ($Length) { $Writer.Write($Bytes,$Offset,$Length) }
}

function Write-Tree([IO.BinaryWriter]$Writer,[string]$Directory,[string]$Prefix) {
    foreach ($entry in Get-ChildItem -LiteralPath $Directory -Force | Sort-Object Name) {
        if ($entry.Attributes -band [IO.FileAttributes]::ReparsePoint) { throw 'Reparse points are unsupported' }
        $script:nodeCount++
        if ($script:nodeCount -gt $maxNodes -or $entry.Length -gt $fileLimit) { throw 'Tree exceeds journal limits' }
        $name=$Prefix+$entry.Name
        [byte[]]$bytes=if (!$entry.PSIsContainer) { [IO.File]::ReadAllBytes($entry.FullName) } else { @() }
        Write-Node $Writer $name $entry.PSIsContainer $bytes 0 $bytes.Length
        if ($entry.PSIsContainer) { Write-Tree $Writer $entry.FullName ($name+'/') }
    }
}

$super=New-Object byte[] $sectorBytes
$ascii.GetBytes('OUROSJ06').CopyTo($super,0)
[BitConverter]::GetBytes([uint32]$sectorBytes).CopyTo($super,8)
[BitConverter]::GetBytes([uint32]$slotBytes).CopyTo($super,12)
[BitConverter]::GetBytes([uint32]$slots).CopyTo($super,16)
[BitConverter]::GetBytes([uint32]$maxNodes).CopyTo($super,20)
[BitConverter]::GetBytes([uint32]$fileLimit).CopyTo($super,24)
$hash.ComputeHash($super,0,64).CopyTo($super,64)

function Find-Commit([IO.FileStream]$Stream) {
    if ($Stream.Length -ne $volumeBytes -or
        [Convert]::ToBase64String((Read-Range $Stream 0 $sectorBytes)) -cne [Convert]::ToBase64String($super)) {
        throw 'Unexpected v6 journal geometry or superblock checksum'
    }
    $latest=$null
    for ($slot=0;$slot -lt $slots;$slot++) {
        $start=$sectorBytes+[long]$slot*$slotBytes
        $head=Read-Range $Stream $start $sectorBytes
        if ($ascii.GetString($head,0,8) -cne 'OUROSC06' -or !(Test-Digest $head 0 64 $head[64..95])) { continue }
        $generation=[BitConverter]::ToUInt64($head,8)
        $bytes=[BitConverter]::ToUInt32($head,16)
        if (!$generation -or $generation -gt [long]::MaxValue -or ($generation-1)%$slots -ne $slot -or $bytes -gt $slotBytes-$sectorBytes) { continue }
        $body=Read-Range $Stream ($start+$sectorBytes) $bytes
        if (!(Test-Digest $body 0 $bytes $head[32..63])) { continue }
        try { $entries=@(Read-Snapshot $body) } catch { continue }
        if (!$latest -or $latest.Generation -lt $generation) {
            $latest=[pscustomobject]@{Version=6;Generation=$generation;Entries=$entries;PayloadBytes=$bytes}
        }
    }
    return $latest
}

$stream=$null
$temporary=$null
try {
    if ($PSCmdlet.ParameterSetName -eq 'Inspect') {
        $stream=[IO.File]::OpenRead($path)
        $latest=Find-Commit $stream
        if (!$latest) { throw 'No complete journal generation' }
        $latest
        return
    }
    $memory=[IO.MemoryStream]::new()
    $writer=[IO.BinaryWriter]::new($memory)
    try {
        if ($Backup) {
            $old=Get-OurOSDataBackup $Backup
            if ($old.Version -notin 4,5) { throw 'Migration accepts v4 and v5 backups' }
            foreach ($entry in $old.Entries) { Write-Node $writer $entry.Path $entry.Directory $old.Raw $entry.DataOffset $entry.Bytes }
        } else {
            $directory=Get-Item -LiteralPath $Tree
            if (!$directory.PSIsContainer -or ($directory.Attributes -band [IO.FileAttributes]::ReparsePoint)) { throw 'Use a regular tree directory' }
            $script:nodeCount=0
            Write-Tree $writer $directory.FullName ''
        }
        $body=$memory.ToArray()
    } finally { $writer.Dispose() }
    $entries=@(Read-Snapshot $body)
    if (Test-Path -LiteralPath $path) {
        $stream=[IO.File]::Open($path,'Open','ReadWrite','None')
        $latest=Find-Commit $stream
        if (!$latest -or $latest.Generation -ge [long]::MaxValue) { throw 'Journal requires a complete generation and space in the sequence' }
        $generation=[long]$latest.Generation+1
    } else {
        $temporary=$path+'.partial-'+[guid]::NewGuid().ToString('N')
        $stream=[IO.File]::Open($temporary,'CreateNew','ReadWrite','None')
        $stream.SetLength($volumeBytes)
        $stream.Write($super,0,$super.Length)
        $generation=1L
    }
    $start=$sectorBytes+(($generation-1)%$slots)*$slotBytes
    $head=New-Object byte[] $sectorBytes
    $stream.Position=$start
    $stream.Write($head,0,$head.Length)
    $stream.Flush($true)
    $stream.Write($body,0,$body.Length)
    $stream.Flush($true)
    $ascii.GetBytes('OUROSC06').CopyTo($head,0)
    [BitConverter]::GetBytes([uint64]$generation).CopyTo($head,8)
    [BitConverter]::GetBytes([uint32]$body.Length).CopyTo($head,16)
    $hash.ComputeHash($body).CopyTo($head,32)
    $hash.ComputeHash($head,0,64).CopyTo($head,64)
    $stream.Position=$start
    $stream.Write($head,0,$head.Length)
    $stream.Flush($true)
    $verified=Find-Commit $stream
    if (!$verified -or $verified.Generation -ne $generation -or $verified.Entries.Count -ne $entries.Count) { throw 'Journal readback failed' }
    $stream.Dispose();$stream=$null
    if ($temporary) { [IO.File]::Move($temporary,$path);$temporary=$null }
    $verified
} finally {
    if ($stream) { $stream.Dispose() }
    if ($temporary -and (Test-Path -LiteralPath $temporary)) { Remove-Item -LiteralPath $temporary }
    $hash.Dispose()
}
