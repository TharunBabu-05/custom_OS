[CmdletBinding()]
param([Parameter(Mandatory=$true)][string]$Image,
      [Parameter(Mandatory=$true)][string]$Manifest)
. "$PSScriptRoot/windows-tools.ps1"
. "$PSScriptRoot/data-geometry.ps1"
. "$PSScriptRoot/disk-image-backups.ps1"
$expected=Get-Content -Raw -LiteralPath $Manifest | ConvertFrom-Json
. "$PSScriptRoot/rpi5-profile.ps1"
$console=if ($expected.PSObject.Properties['console']) { $expected.console } else { 'debug' }
$piProfile=Get-Rpi5Profile $console
$path=(Resolve-Path -LiteralPath $Image).Path
$stream=[IO.File]::OpenRead($path)
function Require([bool]$Condition,[string]$Message) { if (!$Condition) { throw $Message } }
try {
    if ($expected.PSObject.Properties['hardware_status'] -or $expected.PSObject.Properties['profile_hardware_status']) {
        Require ($expected.hardware_status -ceq 'ARTIFACT-UNVERIFIED' -and
            $expected.profile_hardware_status -ceq $piProfile.HardwareProfile) 'Image hardware profile metadata mismatch'
    }
    function ReadAt([long]$Offset,[int]$Count) {
        $data=New-Object byte[] $Count
        $stream.Position=$Offset
        $done=0
        while ($done -lt $Count) {
            $read=$stream.Read($data,$done,$Count-$done)
            if (!$read) { throw 'Truncated image' }
            $done+=$read
        }
        return ,$data
    }
    function U16([byte[]]$Data,[int]$Offset) { [BitConverter]::ToUInt16($Data,$Offset) }
    function U32([byte[]]$Data,[int]$Offset) { [BitConverter]::ToUInt32($Data,$Offset) }
    function Same([byte[]]$A,[byte[]]$B) { [Convert]::ToBase64String($A) -ceq [Convert]::ToBase64String($B) }
    $extentVolume=$expected.data_format -eq 6
    Require (($extentVolume -or $stream.Length -eq 134217728) -and $expected.bytes -eq $stream.Length) 'Unexpected image size'
    $mbr=ReadAt 0 512
    Require ($mbr[510] -eq 85 -and $mbr[511] -eq 170 -and $mbr[450] -eq 12) 'Invalid MBR/FAT32 partition type'
    $start=U32 $mbr 454; $total=U32 $mbr 458
    $hasData=$null -ne $expected.PSObject.Properties['data_format']
    if ($extentVolume) {
        $dataSectors=U32 $mbr 474
        Require ($start -eq 2048 -and $total -eq 258048 -and $mbr[466] -eq 0xda -and
            (U32 $mbr 470) -eq 260096 -and $expected.data_lba -eq 260096 -and
            $dataSectors -eq $expected.data_sectors -and (260096L+$dataSectors)*512 -eq $stream.Length) 'Extent image partition mismatch'
        $volume=& "$PSScriptRoot/data-v6-extents.ps1" -Image $path -Disk
        Require ($volume.Generation -eq 1 -and $volume.ValidGenerations -eq 1 -and $volume.Superblocks -eq 2 -and
            $volume.CapacityBytes -eq ([long]$dataSectors*512) -and
            $volume.Entries.Count -eq $expected.data_entries.Count) 'Initial extent checkpoint mismatch'
        $byPath=[Collections.Generic.Dictionary[string,object]]::new([StringComparer]::Ordinal)
        foreach ($entry in $volume.Entries) { $byPath.Add($entry.Path,$entry) }
        foreach ($entry in $expected.data_entries) {
            Require ($byPath.ContainsKey($entry.Path)) "Missing imported path $($entry.Path)"
            $actual=$byPath[$entry.Path]
            Require ($actual.Directory -eq $entry.Directory -and $actual.Bytes -eq $entry.Bytes -and
                ($entry.Directory -or $actual.SHA256 -ceq $entry.SHA256)) "Imported content mismatch $($entry.Path)"
            [void]$byPath.Remove($entry.Path)
        }
    } elseif ($hasData) {
        Require ($expected.data_format -in @(1,2,3,4,5) -and $start -eq 2048 -and $total -eq 258048 -and $mbr[466] -eq 0xda -and
            (U32 $mbr 470) -eq 260096 -and (U32 $mbr 474) -eq 2048 -and $expected.data_lba -eq 260096 -and $expected.data_sectors -eq 2048) 'Data partition extent mismatch'
        $data=ReadAt (260096L*512) (2048*512)
        $version=[int]$expected.data_format
        $geometry=Get-OurOSDataGeometry $version;$files=$geometry.Files;$fileBytes=$geometry.FileBytes
        $payloadBytes=$geometry.PayloadBytes;$bankSectors=$geometry.BankSectors
        $dataHash=[Security.Cryptography.SHA256]::Create()
        try {
            $dataDigest=([BitConverter]::ToString($dataHash.ComputeHash($data))).Replace('-','').ToLowerInvariant()
            Require ($dataDigest -eq $expected.data_sha256) 'Data partition hash mismatch'
            Require ([Text.Encoding]::ASCII.GetString($data,0,8) -ceq 'OUROSDAT' -and (U32 $data 8) -eq $version -and (U32 $data 12) -eq 512 -and
                (U32 $data 16) -eq 2048 -and (U32 $data 20) -eq $bankSectors -and (U32 $data 24) -eq $files -and (U32 $data 28) -eq $fileBytes -and
                [Text.Encoding]::ASCII.GetString($data,512,8) -ceq $geometry.Magic -and (U32 $data 520) -eq $version -and
                (U32 $data 524) -eq 0 -and [BitConverter]::ToUInt64($data,528) -eq 1 -and (U32 $data 536) -eq $payloadBytes) 'Data format fields mismatch'
            Require (Same $dataHash.ComputeHash($data,0,64) $data[64..95]) 'Data superblock checksum mismatch'
            Require (Same $dataHash.ComputeHash($data,512,64) $data[576..607]) 'Data commit checksum mismatch'
            Require (Same $dataHash.ComputeHash($data,1024,$payloadBytes) $data[544..575]) 'Data payload checksum mismatch'
        } finally { $dataHash.Dispose() }
    } else {
        Require ($start -eq 2048 -and $total -eq 260096 -and ($start+$total)*512 -eq $stream.Length) 'Partition extent mismatch'
        Require ((U32 $mbr 470) -eq 0) 'Unexpected extra partitions'
    }
    Require ((U32 $mbr 486) -eq 0 -and (U32 $mbr 502) -eq 0) 'Unexpected extra partitions'
    $boot=ReadAt ([long]$start*512) 512
    $bootLabel=if ($expected.PSObject.Properties['boot_label']) { [string]$expected.boot_label } else { 'OUROSBOOT' }
    Require ($bootLabel -cin 'OUROSBOOT','OUROSV6CUT' -and
        ($bootLabel -cne 'OUROSV6CUT' -or ($extentVolume -and $expected.spare_recovery_test)) -and
        [Text.Encoding]::ASCII.GetString($boot,71,11) -ceq $bootLabel.PadRight(11)) 'Boot volume label mismatch'
    $reserved=U16 $boot 14; $fatSectors=U32 $boot 36
    Require ((U16 $boot 11) -eq 512 -and $boot[13] -eq 1 -and $boot[16] -eq 2 -and
        $reserved -eq 32 -and $fatSectors -eq 2048 -and (U32 $boot 32) -eq $total -and
        (U32 $boot 28) -eq $start -and (U32 $boot 44) -eq 2 -and
        (U16 $boot 17) -eq 0 -and (U16 $boot 22) -eq 0 -and
        (U16 $boot 48) -eq 1 -and (U16 $boot 50) -eq 6 -and
        $boot[510] -eq 85 -and $boot[511] -eq 170) 'Invalid FAT32 BPB'
    $clusters=$total-$reserved-2*$fatSectors
    Require ($clusters -ge 65525 -and ($clusters+2)*4 -le $fatSectors*512) 'Not FAT32 by cluster count'
    Require (Same $boot (ReadAt (($start+6)*512) 512)) 'Backup boot sector mismatch'
    $info=ReadAt (($start+1)*512) 512
    Require (Same $info (ReadAt (($start+7)*512) 512)) 'Backup FSInfo mismatch'
    Require ((U32 $info 0) -eq 0x41615252 -and (U32 $info 484) -eq 0x61417272 -and
        $info[510] -eq 85 -and $info[511] -eq 170) 'Invalid FSInfo signatures'
    $fat=ReadAt (($start+$reserved)*512) ($fatSectors*512)
    Require (Same $fat (ReadAt (($start+$reserved+$fatSectors)*512) ($fatSectors*512))) 'FAT mirror mismatch'
    Require ((U32 $fat 0) -eq 0x0ffffff8 -and (U32 $fat 4) -eq 0x0fffffff) 'Reserved FAT entries invalid'
    $free=0
    for ($cluster=2;$cluster -lt $clusters+2;$cluster++) { if ([BitConverter]::ToUInt32($fat,$cluster*4) -eq 0) { $free++ } }
    Require ($free -eq (U32 $info 488)) 'FSInfo free count mismatch'
    $next=U32 $info 492
    Require ($next -ge 2 -and $next -lt $clusters+2 -and (U32 $fat ($next*4)) -eq 0) 'Invalid next-free hint'
    # Walk root metadata separately from the independent 7-Zip reader below.
    # Root and file clusters have one owner; chains cannot alias, cycle, run
    # outside this partition or leave unaccounted allocated clusters behind.
    $dataLba=$start+$reserved+2*$fatSectors
    $owned=New-Object 'System.Collections.Generic.HashSet[uint32]'
    $rootChain=@();$cluster=2
    while ($true) {
        Require ($cluster -ge 2 -and $cluster -lt $clusters+2 -and $rootChain.Count -lt 128) 'Invalid or oversized root chain'
        Require ($owned.Add([uint32]$cluster)) 'Cyclic root chain'
        $rootChain+=$cluster
        $link=U32 $fat ($cluster*4)
        if ($link -ge 0x0ffffff8 -and $link -le 0x0fffffff) { break }
        Require ($link -ge 2 -and $link -lt $clusters+2) 'Invalid root FAT link'
        $cluster=$link
    }
    $hasSdk=[bool]$expected.PSObject.Properties['sdk_directory']
    if ($hasSdk) { Require ($expected.sdk_directory -ceq 'SDK') 'Unexpected SDK directory path' }
    $hasLib=[bool]$expected.PSObject.Properties['library_directory']
    if ($hasLib) { Require ($expected.library_directory -ceq 'LIB') 'Unexpected library directory path' }
    $subdirectories=@()
    if ($hasSdk) { $subdirectories+='SDK' }
    if ($hasLib) { $subdirectories+='LIB' }
    $rootFiles=@($expected.files | Where-Object { $_.name -notmatch '/' }).Count
    $expectedRoots=[int][Math]::Ceiling(($rootFiles+2+$subdirectories.Count)/16.0)
    Require ($expectedRoots -ge 1 -and $expectedRoots -le 128 -and $rootChain.Count -eq $expectedRoots) 'Root directory chain length mismatch'
    $directory=New-Object byte[] ($rootChain.Count*512)
    for ($i=0;$i -lt $rootChain.Count;$i++) {
        $block=ReadAt (([long]$dataLba+$rootChain[$i]-2)*512) 512
        [Buffer]::BlockCopy($block,0,$directory,$i*512,512)
    }
    Require ([Text.Encoding]::ASCII.GetString($directory,0,11) -ceq $bootLabel.PadRight(11) -and $directory[11] -eq 8 -and
        (U16 $directory 20) -eq 0 -and (U16 $directory 26) -eq 0 -and (U32 $directory 28) -eq 0) 'Invalid root volume label'
    $manifestFiles=@{}
    foreach ($record in $expected.files) {
        Require ($record.name -cmatch '^(?:(?:SDK|LIB)/)?[A-Z0-9_-]{1,8}\.[A-Z0-9_]{1,3}$' -and !$manifestFiles.ContainsKey($record.name) -and
            $record.bytes -gt 0 -and $record.bytes -le [long]$total*512) 'Invalid/duplicate file manifest record'
        $manifestFiles[$record.name]=$record
    }
    $found=New-Object 'System.Collections.Generic.HashSet[string]' ([StringComparer]::Ordinal)
    $directories=@(@{ Bytes=$directory; Prefix=''; First=(32*(1+$subdirectories.Count)) })
    foreach ($name in $subdirectories) {
        $at=$directories.Count*32
        Require ([Text.Encoding]::ASCII.GetString($directory,$at,11) -ceq $name.PadRight(11) -and
            $directory[$at+11] -eq 0x10 -and (U16 $directory ($at+20)) -eq 0 -and
            (U32 $directory ($at+28)) -eq 0) "Invalid $name directory entry"
        $cluster=U16 $directory ($at+26)
        Require ($cluster -ge 2 -and $cluster -lt $clusters+2 -and $owned.Add([uint32]$cluster)) "Invalid $name cluster"
        $link=U32 $fat ($cluster*4)
        Require ($link -ge 0x0ffffff8 -and $link -le 0x0fffffff) "$name directory chain length mismatch"
        $subdirectory=ReadAt (([long]$dataLba+$cluster-2)*512) 512
        for ($dot=0;$dot -lt 2;$dot++) {
            $at=$dot*32
            $dotName=('.'*($dot+1)).PadRight(11)
            $parent=if ($dot) { 0 } else { $cluster }
            Require ([Text.Encoding]::ASCII.GetString($subdirectory,$at,11) -ceq $dotName -and
                $subdirectory[$at+11] -eq 0x10 -and (U16 $subdirectory ($at+20)) -eq 0 -and
                (U16 $subdirectory ($at+26)) -eq $parent -and (U32 $subdirectory ($at+28)) -eq 0) "Invalid $name dot entry"
        }
        $directories+=@{ Bytes=$subdirectory; Prefix=($name+'/'); First=64 }
    }
    foreach ($entry in $directories) {
        $directory=$entry.Bytes
        $prefix=$entry.Prefix
        $first=$entry.First
        $ended=$false
        for ($at=$first;$at -lt $directory.Length;$at+=32) {
            if (!$directory[$at]) {
                $ended=$true
                for ($j=$at;$j -lt $directory.Length;$j++) { Require ($directory[$j] -eq 0) 'Nonzero root bytes after end marker' }
                break
            }
            Require ($directory[$at+11] -eq 0x20) 'Unexpected root directory attributes'
            $base=[Text.Encoding]::ASCII.GetString($directory,$at,8).TrimEnd(' ')
            $extension=[Text.Encoding]::ASCII.GetString($directory,$at+8,3).TrimEnd(' ')
            $name=$prefix+$base+'.'+$extension
            Require ($name -cmatch '^(?:(?:SDK|LIB)/)?[A-Z0-9_-]{1,8}\.[A-Z0-9_]{1,3}$' -and
                [Text.Encoding]::ASCII.GetString($directory,$at,11) -ceq ($base.PadRight(8)+$extension.PadRight(3)) -and
                $found.Add($name) -and $manifestFiles.ContainsKey($name)) 'Invalid/duplicate/unexpected root file'
            $bytes=U32 $directory ($at+28)
            Require ($bytes -eq $manifestFiles[$name].bytes) 'Root file size mismatch'
            $cluster=[uint32](([uint64](U16 $directory ($at+20))*65536)+(U16 $directory ($at+26)))
            $count=[int][Math]::Ceiling($bytes/512.0)
            for ($i=0;$i -lt $count;$i++) {
                Require ($cluster -ge 2 -and $cluster -lt $clusters+2) 'File cluster outside FAT data bounds'
                Require ($owned.Add($cluster)) 'Cross-linked or cyclic file/root cluster'
                $link=U32 $fat ($cluster*4)
                if ($i -eq $count-1) { Require ($link -ge 0x0ffffff8 -and $link -le 0x0fffffff) 'File chain length mismatch' }
                else { Require ($link -ge 2 -and $link -lt $clusters+2) 'Truncated/invalid file chain' }
                $cluster=$link
            }
        }
        Require $ended 'Missing directory end marker'
    }
    Require ($found.Count -eq $manifestFiles.Count) 'Boot file count mismatch'
    Require ($owned.Count -eq $clusters-$free) 'Unowned allocated FAT clusters'
} finally { $stream.Dispose() }

# Independent reader: 7-Zip decodes the MBR, then the FAT32 filesystem and chains.
$seven=Join-Path $ProjectRoot '.dist/7zip/7z.exe'
$work=Join-Path $ProjectRoot ('build/rpi5/image-check-'+[guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $work | Out-Null
if ($extentVolume) {
    # Extract only the independently checked FAT range. A sparse multi-GiB
    # data partition should not materialize as a second dense scratch file.
    $fatPath=Join-Path $work 'boot.fat'
    $source=[IO.File]::OpenRead($path)
    try {
        $fatStream=[IO.File]::Open($fatPath,'CreateNew','Write','None')
        try { Copy-ImageRange $source $fatStream ([long]$start*512) ([long]$total*512) }
        finally { $fatStream.Dispose() }
    } finally { $source.Dispose() }
} else {
    # 7-Zip automatically descends through a single MBR partition into FAT.
    & $seven t $path | Set-Content (Join-Path $work 'fat-test.log')
    if ($LASTEXITCODE -ne 0) { throw 'Independent FAT test failed' }
}
if ($hasData -and !$extentVolume) {
    & $seven x $path "-o$work/partitions" -y | Set-Content (Join-Path $work 'partition-extract.log')
    if ($LASTEXITCODE -ne 0) { throw 'Independent partition extraction failed' }
    $fatPartitions=@(Get-ChildItem -LiteralPath (Join-Path $work 'partitions') -File | Where-Object { $_.Length -eq [long]$total*512 })
    Require ($fatPartitions.Count -eq 1) 'Independent FAT partition size mismatch'
    $fatPath=$fatPartitions[0].FullName
    & $seven t $fatPath | Set-Content (Join-Path $work 'fat-partition-test.log')
    if ($LASTEXITCODE -ne 0) { throw 'Independent FAT partition test failed' }
} elseif (!$extentVolume) { $fatPath=$path }
& $seven x $fatPath "-o$work/files" -y | Set-Content (Join-Path $work 'fat-extract.log')
if ($LASTEXITCODE -ne 0) { throw 'Independent FAT extraction failed' }
$actual=@(Get-ChildItem -LiteralPath (Join-Path $work 'files') -File -Recurse)
Require ($actual.Count -eq $expected.files.Count) 'Unexpected FAT file count'
foreach ($file in $expected.files) {
    Require ($file.name -cmatch '^(?:(?:SDK|LIB)/)?[A-Z0-9_-]{1,8}\.[A-Z0-9_]{1,3}$') 'Invalid manifest name'
    $entry=Join-Path $work "files/$($file.name)"
    Require ((Get-Item -LiteralPath $entry).Length -eq $file.bytes -and
        (Get-FileHash -LiteralPath $entry -Algorithm SHA256).Hash -eq $file.sha256) "File mismatch: $($file.name)"
}
if ($extentVolume -and $expected.spare_recovery_test) {
    . "$PSScriptRoot/data-backup.ps1"
    $legacy=Get-OurOSDataBackup (Join-Path $work 'files/DEMO.BAK')
    $cut=@($legacy.Entries | Where-Object { $_.Path -ceq 'cut32.txt' -and !$_.Directory })
    Require ($legacy.Version -eq 4 -and $legacy.Version -eq $expected.data_source_version -and
        $legacy.SHA256 -ceq $expected.data_source_sha256 -and $cut.Count -eq 1 -and
        [Text.Encoding]::ASCII.GetString($legacy.Raw,$cut[0].DataOffset,$cut[0].Bytes) -ceq 'before-cut' -and
        [IO.File]::ReadAllText((Join-Path $work 'files/CUTTEST.TAG')) -ceq "OurOS spare-media cut test v1`n") 'Spare recovery fixture mismatch'
}
$config=Get-Content -Raw -LiteralPath (Join-Path $work 'files/CONFIG.TXT')
$reviewed=Get-Content -Raw -LiteralPath (Join-Path $ProjectRoot $piProfile.Config)
$reviewed=$reviewed.Replace('kernel=ouros-rpi5.img','kernel=OUROS.IMG').Replace('device_tree=bcm2712-rpi-5-b.dtb','device_tree=PI5.DTB')
Require ($config -ceq $reviewed) 'Boot configuration mismatch'
$assets=Get-Content -Raw -LiteralPath (Join-Path $ProjectRoot 'boot/rpi5/assets.json') | ConvertFrom-Json
Require ((Get-FileHash (Join-Path $work 'files/PI5.DTB')).Hash -eq $assets.files[0].sha256) 'DTB pin mismatch'
if ($expected.PSObject.Properties['wifi_revision']) {
    $wifiPins=Get-Content -Raw (Join-Path $ProjectRoot 'boot/wifi/assets.json') | ConvertFrom-Json
    Require ($expected.wifi_revision -eq $wifiPins.revision) 'Wi-Fi revision mismatch'
    foreach ($asset in $wifiPins.files) {
        $file=Join-Path $work "files/$($asset.name)"
        if ($asset.name -ceq 'FW43455.BIN' -and !(Test-Path -LiteralPath $file)) {
            $input=[IO.File]::OpenRead((Join-Path $work 'files/FW43455.GZ'))
            $sha=[Security.Cryptography.SHA256]::Create()
            try {
                $gzip=[IO.Compression.GZipStream]::new($input,[IO.Compression.CompressionMode]::Decompress)
                try {
                    $plain=New-Object byte[] $asset.bytes
                    $used=0
                    while ($used -lt $plain.Length) {
                        $n=$gzip.Read($plain,$used,$plain.Length-$used)
                        if (!$n) { break }
                        $used+=$n
                    }
                    $hash=[BitConverter]::ToString($sha.ComputeHash($plain)).Replace('-','')
                    Require ($used -eq $asset.bytes -and $gzip.ReadByte() -eq -1 -and $hash -eq $asset.sha256) 'Compressed Wi-Fi asset pin mismatch'
                } finally { $gzip.Dispose() }
            } finally { $sha.Dispose();$input.Dispose() }
        } else {
            Require ((Get-Item -LiteralPath $file).Length -eq $asset.bytes -and (Get-FileHash -LiteralPath $file -Algorithm SHA256).Hash -eq $asset.sha256) "Wi-Fi asset pin mismatch: $($asset.name)"
        }
    }
}
$kernel=[IO.File]::ReadAllBytes((Join-Path $work 'files/OUROS.IMG'))
Require (Test-Rpi5KernelConsole $kernel $console) 'Kernel/console profile mismatch'
Assert-Rpi5ImageHeader $kernel (Get-Rpi5DtbAddress (Get-Content -LiteralPath (Join-Path $work 'files/CONFIG.TXT')))
Write-Output 'PASS: MBR, FAT32 geometry/backups/mirrors/free space, independent extraction, all file hashes and boot configuration.'
if ($extentVolume) { Write-Output 'PASS: verified initial v6 checkpoint and imported file hashes directly from the disk image.' }
