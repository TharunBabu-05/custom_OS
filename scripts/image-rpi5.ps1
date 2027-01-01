# Writes a regular project-local disk-image file; never opens a physical device.
[CmdletBinding()]
param([ValidateSet('debug','header')][string]$Console = 'debug',[ValidateSet(1,2,3,4,5,6)][int]$DataVersion=4,[string]$DataBackup,
      [string[]]$Repository,[switch]$SpareRecoveryTest,[switch]$WriteBack,[switch]$Uncached,[switch]$KeepBuildFiles,[switch]$BuildOnly,
      [ValidateRange(2,64)][int]$DataSizeGiB=2,[switch]$CompressBootAssets,[string[]]$TestBootFile,
      [switch]$CrashSymbols,[switch]$OurHVGuest,[switch]$ZlibPort,[switch]$LuaPort,[string]$ExecSigningKey,[switch]$AB,
      [switch]$Rescue,[string[]]$PackageTrustPin,[switch]$Locked)
. "$PSScriptRoot/windows-tools.ps1"
. "$PSScriptRoot/rpi5-profile.ps1"
. "$PSScriptRoot/disk-image-backups.ps1"
. "$PSScriptRoot/reproducible.ps1"
$extentVolume=$DataVersion -eq 6
if ($Rescue -and ($Console -ne 'header' -or $AB)) { throw 'Use -Rescue with the separate header-console image.' }
# The default image runs any ELF, so programs built with the SDK work. A
# locked image runs only ELFs signed with this key; it is a separate build.
if ($Locked -and !$ExecSigningKey) {
    throw 'A locked image needs -ExecSigningKey with the P-256 private key whose signatures it will accept.'
}
if ($Locked -and ($Rescue -or $TestBootFile)) { throw 'A locked image cannot carry rescue or unsigned test files.' }
if ($AB -and ($extentVolume -or $SpareRecoveryTest -or $TestBootFile -or $BuildOnly)) {
    throw 'A/B distribution requires a standard v1-v5 image with no test fixtures'
}
$bootLabel=if ($extentVolume -and $SpareRecoveryTest) { 'OUROSV6CUT' } else { 'OUROSBOOT' }
if ($SpareRecoveryTest -and $DataVersion -notin 5,6) { throw 'SpareRecoveryTest requires v5 or v6' }
if ($PSBoundParameters.ContainsKey('DataSizeGiB') -and !$extentVolume) { throw 'DataSizeGiB requires v6' }
if ($extentVolume -and $SpareRecoveryTest -and $DataBackup) { throw 'The v6 spare recovery fixture uses its own v4 archive' }
$piProfile=Get-Rpi5Profile $Console
$out=Join-Path $ProjectRoot $piProfile.Output
$work=Join-Path $out ('disk-stage-'+[guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Force -Path $work | Out-Null
$executionKey=@()
if ($ExecSigningKey) {
    $ExecSigningKey=(Resolve-Path -LiteralPath $ExecSigningKey).Path
    $executionKey=@((Join-Path $work 'exec-public.bin'))
    & python "$PSScriptRoot/sign-elf.py" public $ExecSigningKey $executionKey[0]
    if ($LASTEXITCODE) { throw 'Could not export the execution verification key' }
}
& "$PSScriptRoot/package-rpi5.ps1" -Console $Console -KeepBuildFiles:$KeepBuildFiles -ExecPublicKey $executionKey -PackageTrustPin $PackageTrustPin
$bundle=Join-Path $work 'bundle'
Expand-Archive -LiteralPath (Join-Path $out 'ouros-rpi5-boot-files.zip') -DestinationPath $bundle
& "$PSScriptRoot/verify-rpi5-package.ps1" -Directory $bundle
$files=Join-Path $work 'files'
New-Item -ItemType Directory -Path $files | Out-Null
. "$PSScriptRoot/data-backup.ps1"
if ($Repository) {
    . "$PSScriptRoot/rpi5-update-files.ps1"
    foreach ($source in $Repository) {
        $entry=Get-Item -LiteralPath $source
        if ($entry.PSIsContainer -or !$entry.Name.EndsWith('.OPR',[StringComparison]::Ordinal) -or
            !(Test-Rpi5UpdateName $entry.Name) -or $entry.Length -lt 144 -or $entry.Length -gt 65536) { throw 'Invalid repository fixture' }
        Copy-Item -LiteralPath $entry.FullName -Destination (Join-Path $files $entry.Name)
    }
}
if ($SpareRecoveryTest) {
    [IO.File]::WriteAllText((Join-Path $files 'CUTTEST.TAG'),"OurOS spare-media cut test v1`n",[Text.Encoding]::ASCII)
}
if ($DataBackup -and !$extentVolume) {
    $backup=Get-OurOSDataBackup $DataBackup
    if ($backup.Version -ne $DataVersion -and !($DataVersion -eq 5 -and $backup.Version -eq 4)) { throw 'Backup format is incompatible with the target data format' }
    [IO.File]::WriteAllBytes((Join-Path $files 'DATA.BAK'),$backup.Raw)
}
# Public demonstration archive: restoring it is always explicit and empty-target-only.
[byte[]]$pattern=New-Object byte[] 8192;for ($i=0;$i -lt $pattern.Length;$i++) { $pattern[$i]=[byte]($i%256) }
if ($DataVersion -eq 1) { $pattern=New-Object byte[] 4096;for ($i=0;$i -lt $pattern.Length;$i++) { $pattern[$i]=[byte]($i%256) } }
$demoVersion=if ($DataVersion -ge 5) { 4 } else { $DataVersion }
$demoFiles=@(@{Name='restore.txt';Data=[Text.Encoding]::ASCII.GetBytes("OurOS verified backup restore.`n")},@{Name='pattern.bin';Data=$pattern})
if ($extentVolume -and $SpareRecoveryTest) {
    $demoFiles+=@{Name='cut32.txt';Data=[Text.Encoding]::ASCII.GetBytes('before-cut')}
}
$demo=New-OurOSDataBackup -Version $demoVersion -Files $demoFiles
[IO.File]::WriteAllBytes((Join-Path $files 'DEMO.BAK'),$demo)
[byte[]]$large=New-Object byte[] 16384;for ($i=0;$i -lt $large.Length;$i++) { $large[$i]=[byte](($i*29+7)%256) }
[IO.File]::WriteAllBytes((Join-Path $files 'LARGE.BIN'),$large)
if ($DataVersion -eq 5) {
    [byte[]]$extent=New-Object byte[] 32768
    for ($i=0;$i -lt $extent.Length;$i++) { $extent[$i]=[byte](($i*13+5)%256) }
    [IO.File]::WriteAllBytes((Join-Path $files 'EXTENT.BIN'),$extent)
}
& "$PSScriptRoot/build-apps.ps1" -Symbols:$CrashSymbols
if ($ZlibPort) {
    & "$PSScriptRoot/build-zlib-port.ps1"
    Copy-Item -LiteralPath (Join-Path $ProjectRoot 'build/zlib-port/ZEXAMPLE.ELF'),
        (Join-Path $ProjectRoot 'build/zlib-port/ZLIBLIC.TXT') -Destination $files
}
if ($LuaPort) {
    & "$PSScriptRoot/build-lua-port.ps1"
    foreach ($name in @('LUA54.ELF','LUALIC.HTM','NEWLIB.TXT')) {
        Copy-Item -LiteralPath (Join-Path $ProjectRoot "build/lua-port/$name") -Destination $files
    }
}
if ($CrashSymbols) {
    Copy-Item -LiteralPath (Join-Path $out 'kernel.symbin') -Destination (Join-Path $files 'KERNEL.SYM')
}
if ($OurHVGuest) {
    & "$PSScriptRoot/build-ourhv-guest.ps1"
    Copy-Item -LiteralPath (Join-Path $ProjectRoot 'build/ourhv/HVGUEST.BIN') -Destination $files
}
Get-ChildItem -LiteralPath (Join-Path $ProjectRoot 'build/apps') -File | Where-Object {
    $_.Extension -eq '.ELF' -or ($CrashSymbols -and $_.Extension -eq '.SYM')
} | ForEach-Object {
    Copy-Item -LiteralPath $_.FullName -Destination (Join-Path $files $_.Name)
}
$libraries=Join-Path $files 'LIB'
New-Item -ItemType Directory -Path $libraries | Out-Null
Copy-Item -LiteralPath (Join-Path $ProjectRoot 'build/apps/LIBC.SO') -Destination $libraries
Copy-Item -LiteralPath (Join-Path $ProjectRoot 'build/apps/LD-OUROS.SO') -Destination $files
if ($ExecSigningKey) {
    & python "$PSScriptRoot/sign-elf.py" directory $ExecSigningKey $files
    if ($LASTEXITCODE) { throw 'ELF signing failed' }
    & python "$PSScriptRoot/sign-elf.py" directory $ExecSigningKey $libraries
    if ($LASTEXITCODE) { throw 'Library signing failed' }
}
Get-ChildItem -LiteralPath (Join-Path $ProjectRoot 'user/shell') -File -Filter '*.OSH' |
    Copy-Item -Destination $files
foreach ($file in $TestBootFile) {
    if (!$BuildOnly) { throw 'TestBootFile requires BuildOnly' }
    $source=Get-Item -LiteralPath $file -ErrorAction Stop
    if ($source.PSIsContainer -or $source.Name -cnotmatch '^QTEST[A-Z0-9]{1,3}\.(DER|BIN)$') {
        throw "Invalid test boot fixture name $($source.Name)"
    }
    Copy-Item -LiteralPath $source.FullName -Destination $files
}
# Explicit 8.3 names avoid dependence on a custom long-filename implementation.
$map=[ordered]@{'OUROS.IMG'='ouros-rpi5.img';'PI5.DTB'='bcm2712-rpi-5-b.dtb';
    'COPYING.TXT'='COPYING.linux';'LICENSE.TXT'='LICENCE.broadcom';'OUROSLIC.TXT'='OUROSLIC.TXT'}
foreach ($name in $map.Keys) { Copy-Item -LiteralPath (Join-Path $bundle $map[$name]) -Destination (Join-Path $files $name) }
. "$PSScriptRoot/wifi-assets.ps1"
foreach ($asset in $WifiAssets.files) {
    $originalAsset=Join-Path $WifiCache $asset.name
    if ($CompressBootAssets -and $asset.name -ceq 'FW43455.BIN') {
        $sourceFile=[IO.File]::OpenRead($originalAsset)
        try {
            $packedFile=[IO.File]::Create((Join-Path $files 'FW43455.GZ'))
            try {
                $gzip=[IO.Compression.GZipStream]::new($packedFile,[IO.Compression.CompressionLevel]::Optimal,$true)
                try { $sourceFile.CopyTo($gzip) } finally { $gzip.Dispose() }
            } finally { $packedFile.Dispose() }
        } finally { $sourceFile.Dispose() }
    } else { Copy-Item -LiteralPath $originalAsset -Destination (Join-Path $files $asset.name) }
}
$config=Get-Content -Raw -LiteralPath (Join-Path $bundle 'config.txt')
$config=$config.Replace('kernel=ouros-rpi5.img','kernel=OUROS.IMG').Replace('device_tree=bcm2712-rpi-5-b.dtb','device_tree=PI5.DTB')
[IO.File]::WriteAllText((Join-Path $files 'CONFIG.TXT'),$config,[Text.Encoding]::ASCII)
. "$PSScriptRoot/data-geometry.ps1"
$storageDescription=if ($extentVolume) {
    "/data is OurFS v6 on a ${DataSizeGiB} GiB partition. Use datawrite on at the monitor to enable writes for this boot."
} else {
    $geometry=Get-OurOSDataGeometry $DataVersion
    $kind=if ($DataVersion -eq 5) { 'extents' } else { 'snapshot' }
    "/data is $kind v$DataVersion with $($geometry.Files) nodes and up to $($geometry.FileBytes) bytes per file.`nThe data partition is 1 MiB."
}
if ($Console -eq 'header') {
    # The default is write-back kernel text, heap and EL0 backing.
    if ($WriteBack -and $Uncached) { throw 'Choose -WriteBack or -Uncached, not both' }
    $bootArgs=if ($WriteBack) { 'ouros.startup=shell ouros.cache=wb' } elseif ($Uncached) { 'ouros.startup=shell ouros.cache=nc' } else { 'ouros.startup=shell' }
    if ($Rescue) { $bootArgs=$bootArgs.Replace('ouros.startup=shell','ouros.startup=rescue') }
    if ($ExecSigningKey) { $bootArgs+=' ouros.enforce_sig=1' }
    [IO.File]::WriteAllText((Join-Path $files 'CMDLINE.TXT'),$bootArgs+[char]10,[Text.Encoding]::ASCII)
    $quickStart=@'
Connect Pi pins 8 TX -> adapter RXD, 10 RX <- adapter TXD, and 6 GND.
Use 3.3 V signals and leave the adapter's power pins disconnected.
CMDLINE.TXT selects the startup shell. In the shell, use help or df.
Use exit to reach the monitor, then startup to relaunch the shell.
HDMI text and supported USB boot keyboards are available when detected.
'@
    if ($Rescue) {
        $quickStart=@'
Connect the 3.3 V header UART to the Pi. Leave adapter power pins disconnected.
CMDLINE.TXT selects the read-only rescue monitor. Use storageinit and osstatus.
'@
    }
} else {
    if ($ExecSigningKey) {
        [IO.File]::WriteAllText((Join-Path $files 'CMDLINE.TXT'),"ouros.enforce_sig=1`n",[Text.Encoding]::ASCII)
    }
    $quickStart=@'
Use the dedicated 3-pin debug connector between the HDMI ports.
Use help at the kernel monitor to inspect the available commands.
'@
}
$readme=@"
OurOS Raspberry Pi 5 disk image
$($piProfile.HardwareEvidence)
A newly built image needs its own physical boot check.

Console: $($piProfile.Uart), 115200 baud, 8N1, no flow control.
$quickStart

STORAGE
Root / is volatile RAMFS. /boot is read-only FAT32.
$storageDescription
Reflashing replaces both partitions.
At the monitor, use storagetest and datacheck after boot on the header profile.

BOOT ASSETS
OUROS.IMG is the AArch64 kernel, PI5.DTB is the pinned board device tree,
and CONFIG.TXT selects the firmware boot profile. User programs use *.ELF.
COPYING.TXT, LICENSE.TXT and WIFILIC.TXT retain upstream notices.
OUROSLIC.TXT contains the MIT license for original OurOS source.
SOURCE.TXT records the asset source revisions. See PROVENANCE.md in the repo.

For commands and scope, see docs/rpi5-boot.md, docs/shell-workflows.md,
and proofs/README.md in the source repository.
"@
[IO.File]::WriteAllText((Join-Path $files 'README.TXT'),$readme,[Text.Encoding]::ASCII)
$assets=Get-Content -Raw (Join-Path $ProjectRoot 'boot/rpi5/assets.json') | ConvertFrom-Json
$source=@"
Official DTB and notices: $($assets.repository)/tree/$($assets.revision)/boot
Wi-Fi vendor assets: $($WifiAssets.repository)/tree/$($WifiAssets.revision)/debian/config/brcm80211
FW43455.BIN is Cypress radio firmware. Retain WIFILIC.TXT.
Original OurOS source uses the MIT License in OUROSLIC.TXT.
The upstream DTB retains its original notices and corresponding-source terms.
See PROVENANCE.md in the source repository for details.
"@
[IO.File]::WriteAllText((Join-Path $files 'SOURCE.TXT'),$source,[Text.Encoding]::ASCII)
$sdk=Join-Path $files 'SDK'
New-Item -ItemType Directory -Path $sdk | Out-Null
foreach ($name in @('USER.H','LIBC.H','STDIO.H','STRING.H','START.S','EXAMPLE.C','HELPER.C','MAKEFILE.TXT')) {
    Copy-Item -LiteralPath (Join-Path $ProjectRoot "user/sdk/$name") -Destination $sdk
}
$sdkObject=Join-Path $work 'libuos.o'
Invoke-Tool gcc @('-mcpu=cortex-a53','-c',(Join-Path $ProjectRoot 'user/sdk/libuos.S'),'-o',$sdkObject)
Invoke-Tool ar @('rcsD',(Join-Path $sdk 'LIBUOS.A'),$sdkObject)
$sdkEntries=@(Get-OurOSOrderedFiles $sdk)
$libEntries=@(Get-OurOSOrderedFiles $libraries)
if ($sdkEntries.Count -gt 13 -or $libEntries.Count -gt 13) { throw 'A boot subdirectory exceeds one FAT sector' }
$entries=@(Get-OurOSOrderedFiles $files)
$stamp=Get-OurOSDosTime
$fatDate=(($stamp.Year-1980) -shl 9) -bor ($stamp.Month -shl 5) -bor $stamp.Day
$fatTime=($stamp.Hour -shl 11) -bor ($stamp.Minute -shl 5) -bor ($stamp.Second -shr 1)
# Volume label, two directories, files and the explicit end marker.
$rootClusters=[int][Math]::Ceiling(($entries.Count+4)/16.0)
# 128 one-sector clusters hold 2,044 entries; the kernel follows a root chain of up to 32,768.
if ($rootClusters -lt 1 -or $rootClusters -gt 128) { throw 'Root directory capacity exceeded' }

# The boot partition has the same geometry on all data formats.
$sector=512; $start=2048; $dataStart=260096; $total=$dataStart-$start
$dataSectors=if ($extentVolume) { [uint32]($DataSizeGiB*1GB/$sector) } else { 2048 }
$diskSectors=$dataStart+$dataSectors
$reserved=32; $fatSectors=2048; $clusters=$total-$reserved-2*$fatSectors
if ($clusters -lt 65525 -or ($clusters+2)*4 -gt $fatSectors*$sector) { throw 'Invalid FAT32 geometry' }
$dataLba=$start+$reserved+2*$fatSectors
$imageName=if ($DataVersion -eq 5) { $piProfile.Image.Replace('.img','-extents-v5.img') } else { $piProfile.Image }
if ($Rescue) { $imageName=$imageName.Replace('.img','-rescue.img') }
if ($Locked) { $imageName=$imageName.Replace('.img','-locked.img') }
$image=Join-Path $out $imageName
$temporary=Join-Path $work 'disk.img'
function Put16([byte[]]$Buffer,[int]$Offset,[uint16]$Value) { [BitConverter]::GetBytes($Value).CopyTo($Buffer,$Offset) }
function Put32([byte[]]$Buffer,[int]$Offset,[uint32]$Value) { [BitConverter]::GetBytes($Value).CopyTo($Buffer,$Offset) }
function PutText([byte[]]$Buffer,[int]$Offset,[string]$Value) { [Text.Encoding]::ASCII.GetBytes($Value).CopyTo($Buffer,$Offset) }
$mode=[IO.FileMode]::CreateNew
if ($extentVolume) {
    $volumePath=Join-Path $work 'data.v6extents'
    $extentArgs=@{Image=$volumePath;SizeGiB=$DataSizeGiB}
    if ($SpareRecoveryTest) { $extentArgs.Backup=Join-Path $files 'DEMO.BAK' }
    elseif ($DataBackup) { $extentArgs.Backup=$DataBackup }
    else { $extentArgs.Tree=(New-Item -ItemType Directory -Path (Join-Path $work 'empty')).FullName }
    $expectedData=if ($extentArgs.Backup) { Get-OurOSDataBackup $extentArgs.Backup }
    $volume=& "$PSScriptRoot/data-v6-extents.ps1" @extentArgs
    [IO.File]::Open($temporary,'CreateNew','Write','None').Dispose()
    & fsutil.exe sparse setflag $temporary
    if ($LASTEXITCODE -ne 0) { throw 'The image directory must support sparse files' }
    $mode=[IO.FileMode]::Open
}
$stream=[IO.File]::Open($temporary,$mode,[IO.FileAccess]::ReadWrite,[IO.FileShare]::None)
try {
    $stream.SetLength([long]$diskSectors*$sector)
    function WriteAt([long]$Offset,[byte[]]$Bytes) {
        $stream.Position=$Offset
        $stream.Write($Bytes,0,$Bytes.Length)
    }
    $mbr=New-Object byte[] 512
    Put32 $mbr 440 0x4f55524f
    $mbr[446]=0x80; $mbr[447]=0x20; $mbr[448]=0x21; $mbr[449]=0
    $mbr[450]=0x0c; $mbr[451]=0xfe; $mbr[452]=0xff; $mbr[453]=0xff
    Put32 $mbr 454 $start; Put32 $mbr 458 $total
    $mbr[466]=0xda; $mbr[467]=0xfe; $mbr[468]=0xff; $mbr[469]=0xff
    Put32 $mbr 470 $dataStart; Put32 $mbr 474 $dataSectors
    $mbr[510]=0x55; $mbr[511]=0xaa
    WriteAt 0 $mbr
    $boot=New-Object byte[] 512
    $boot[0]=0xeb; $boot[1]=0x58; $boot[2]=0x90
    PutText $boot 3 'OUR0S   '
    Put16 $boot 11 512; $boot[13]=1; Put16 $boot 14 $reserved; $boot[16]=2
    $boot[21]=0xf8; Put16 $boot 24 63; Put16 $boot 26 255
    Put32 $boot 28 $start; Put32 $boot 32 $total; Put32 $boot 36 $fatSectors
    Put32 $boot 44 2; Put16 $boot 48 1; Put16 $boot 50 6
    $boot[64]=0x80; $boot[66]=0x29; Put32 $boot 67 0x4f555235
    PutText $boot 71 ($bootLabel.PadRight(11)); PutText $boot 82 'FAT32   '
    $boot[90]=0xeb; $boot[91]=0xfe # x86 loop, irrelevant to Pi firmware.
    $boot[510]=0x55; $boot[511]=0xaa
    WriteAt ($start*$sector) $boot
    WriteAt (($start+6)*$sector) $boot
    $fat=New-Object byte[] ($fatSectors*$sector)
    Put32 $fat 0 0x0ffffff8; Put32 $fat 4 0x0fffffff
    for ($i=0;$i -lt $rootClusters;$i++) {
        $value=if ($i -eq $rootClusters-1) { 0x0fffffff } else { 3+$i }
        Put32 $fat ((2+$i)*4) $value
    }
    $directory=New-Object byte[] ($rootClusters*512)
    PutText $directory 0 ($bootLabel.PadRight(11)); $directory[11]=8
    $groups=@(@{ Entries=$entries; Bytes=$directory; Prefix=''; First=3 })
    $nextCluster=2+$rootClusters
    foreach ($subdirectory in @(@{ Name='SDK'; Entries=$sdkEntries },@{ Name='LIB'; Entries=$libEntries })) {
        $cluster=$nextCluster++
        $at=($groups.Count)*32
        PutText $directory $at ($subdirectory.Name.PadRight(11))
        $directory[$at+11]=0x10
        Put16 $directory ($at+26) $cluster
        Put32 $fat ($cluster*4) 0x0fffffff
        $table=New-Object byte[] 512
        PutText $table 0 ('.'.PadRight(11))
        Put16 $table 26 $cluster
        PutText $table 32 ('..'.PadRight(11))
        $table[11]=$table[43]=0x10
        $groups+=@{ Entries=$subdirectory.Entries; Bytes=$table; Prefix=($subdirectory.Name+'/'); First=2; Cluster=$cluster }
    }
    $records=@()
    foreach ($group in $groups) {
        $slot=$group.First
        $table=$group.Bytes
        foreach ($entry in $group.Entries) {
            if ($entry.Name -cnotmatch '^[A-Z0-9_-]{1,8}\.[A-Z0-9_]{1,3}$' -or $entry.Length -eq 0) { throw "Unsupported file: $($entry.Name)" }
            $contents=[IO.File]::ReadAllBytes($entry.FullName)
            $count=[int][Math]::Ceiling($contents.Length/512.0)
            if ($nextCluster+$count -gt $clusters+2) { throw 'Image full' }
            for ($i=0;$i -lt $count;$i++) {
                $value=if ($i -eq $count-1) { 0x0fffffff } else { $nextCluster+$i+1 }
                Put32 $fat (($nextCluster+$i)*4) $value
            }
            WriteAt (([long]$dataLba+$nextCluster-2)*$sector) $contents
            $offset=$slot*32; $parts=$entry.Name.Split('.')
            PutText $table $offset ($parts[0].PadRight(8)+$parts[1].PadRight(3))
            $table[$offset+11]=0x20
            Put16 $table ($offset+14) $fatTime; Put16 $table ($offset+16) $fatDate
            Put16 $table ($offset+18) $fatDate
            Put16 $table ($offset+22) $fatTime; Put16 $table ($offset+24) $fatDate
            Put16 $table ($offset+20) ([uint16]($nextCluster -shr 16))
            Put16 $table ($offset+26) ([uint16]($nextCluster -band 65535))
            Put32 $table ($offset+28) $contents.Length
            $records+=[ordered]@{name=($group.Prefix+$entry.Name);bytes=$contents.Length;sha256=(Get-FileHash $entry.FullName -Algorithm SHA256).Hash}
            $nextCluster+=$count; $slot++
        }
        if ($group.Cluster) { WriteAt (([long]$dataLba+$group.Cluster-2)*$sector) $table }
    }
    WriteAt ([long]$dataLba*$sector) $directory
    WriteAt (($start+$reserved)*$sector) $fat
    WriteAt (($start+$reserved+$fatSectors)*$sector) $fat
    $fsinfo=New-Object byte[] 512
    Put32 $fsinfo 0 0x41615252; Put32 $fsinfo 484 0x61417272
    Put32 $fsinfo 488 ($clusters-($nextCluster-2)); Put32 $fsinfo 492 $nextCluster
    $fsinfo[510]=0x55; $fsinfo[511]=0xaa
    WriteAt (($start+1)*$sector) $fsinfo
    WriteAt (($start+7)*$sector) $fsinfo
    $extra=New-Object byte[] 512; $extra[510]=0x55; $extra[511]=0xaa
    WriteAt (($start+2)*$sector) $extra; WriteAt (($start+8)*$sector) $extra
    if ($extentVolume) {
        $stream.Position=[long]$dataStart*$sector
        $dataStream=[IO.File]::OpenRead($volumePath)
        try { Copy-ImageRange $dataStream $stream 0 $volume.PopulatedBytes }
        finally { $dataStream.Dispose() }
    } else {
        . "$PSScriptRoot/data-format.ps1"
        $dataPartition=New-OurOSDataPartition -Version $DataVersion
        WriteAt ([long]$dataStart*$sector) $dataPartition
        $dataHasher=[Security.Cryptography.SHA256]::Create()
        try { $dataDigest=([BitConverter]::ToString($dataHasher.ComputeHash($dataPartition))).Replace('-','').ToLowerInvariant() } finally { $dataHasher.Dispose() }
    }
    $stream.Flush($true)
} finally { $stream.Dispose() }
$manifest=[ordered]@{board='Raspberry Pi 5 Model B';status='EXPERIMENTAL';
    hardware_status='ARTIFACT-UNVERIFIED';profile_hardware_status=$piProfile.HardwareProfile;
    source_commit=(Get-OurOSSourceCommit $ProjectRoot);
    bytes=[long]$diskSectors*$sector;partition_lba=$start;partition_sectors=$total;fat='FAT32';
    asset_revision=$assets.revision;wifi_revision=$WifiAssets.revision;console=$Console;files=$records;sdk_directory='SDK';library_directory='LIB';
    data_format=$DataVersion;data_lba=$dataStart;data_sectors=$dataSectors}
if ($Rescue) { $manifest.startup_profile='rescue' }
# 'enforced' runs only signed ELFs; 'off' runs any ELF, including SDK builds.
$manifest.signed_execution=if ($ExecSigningKey) { 'enforced' } else { 'off' }
if ($extentVolume) {
    $manifest.data_entries=@()
    $manifest.spare_recovery_test=[bool]$SpareRecoveryTest
    $manifest.boot_label=$bootLabel
    if ($expectedData) {
        $manifest.data_entries=@($expectedData.Entries | Select-Object Path,Directory,Bytes,SHA256)
        $manifest.data_source_version=$expectedData.Version
        $manifest.data_source_sha256=$expectedData.SHA256
    }
} else { $manifest.data_sha256=$dataDigest }
$manifestPath=Join-Path $work 'image-manifest.json'
$manifest | ConvertTo-Json -Depth 6 | Set-Content -Encoding ASCII $manifestPath
& "$PSScriptRoot/verify-rpi5-image.ps1" -Image $temporary -Manifest $manifestPath
if ($extentVolume) {
    $name=if ($Rescue) { 'OurOS-Pi5-v6-rescue.img' } elseif ($SpareRecoveryTest) { 'OurOS-Pi5-v6-spare.img' } else { 'OurOS-Pi5-v6.img' }
    $verifiedImage=Join-Path $work $name
    [IO.File]::Move($temporary,$verifiedImage)
    Write-Output "IMAGE: $verifiedImage"
    Write-Output "MANIFEST: $manifestPath"
    return
}
if ($AB) {
    $archive=Join-Path $ProjectRoot "image_files/OurOS-Pi5-$Console-AB.zip"
    & python "$PSScriptRoot/image-rpi5-ab.py" $temporary $archive
    if ($LASTEXITCODE) { throw 'A/B image packaging failed' }
    $verifiedSource=Get-ArtifactPath $temporary $work
    Remove-Item -LiteralPath $verifiedSource
    return
}
if ($BuildOnly) { Write-Output "IMAGE: $temporary";return }
# The two-file startup update cannot carry the signed EL0 binaries.
if ($Console -eq 'header' -and !$ExecSigningKey -and !$Rescue) {
    $update=Join-Path $work 'OurOS-startup-boot-update.zip'
    $bootFiles=@((Join-Path $files 'OUROS.IMG'),(Join-Path $files 'CMDLINE.TXT'))
    Write-OurOSZip $update @($bootFiles | ForEach-Object { Get-Item -LiteralPath $_ })
    $roundtrip=Join-Path $work 'update-check'
    Expand-Archive -LiteralPath $update -DestinationPath $roundtrip
    if (@(Get-ChildItem -LiteralPath $roundtrip).Count -ne 2) { throw 'Unexpected startup update contents' }
    foreach ($file in $bootFiles) {
        $entry=Join-Path $roundtrip ([IO.Path]::GetFileName($file))
        if ((Get-FileHash -LiteralPath $entry).Hash -cne (Get-FileHash -LiteralPath $file).Hash) { throw 'Startup update hash mismatch' }
    }
    Copy-Item -LiteralPath $update -Destination (Join-Path $out 'OurOS-startup-boot-update.zip') -Force
}
# Promote only a verified artifact. Output paths are fixed project-local files.
if (Test-Path -LiteralPath $image) { & "$PSScriptRoot/archive-images.ps1" -Image $image }
Copy-Item -LiteralPath $temporary -Destination $image -Force
Copy-Item -LiteralPath $manifestPath -Destination "$image.json" -Force
$digest=(Get-FileHash -LiteralPath $image -Algorithm SHA256).Hash.ToLowerInvariant()
"$digest  $([IO.Path]::GetFileName($image))" | Set-Content -Encoding ASCII "$image.sha256"
& "$PSScriptRoot/archive-images.ps1" -Image $image
& "$PSScriptRoot/compress-image.ps1" -Image $image
if (!$KeepBuildFiles) { & "$PSScriptRoot/clean-build.ps1" -IncludeTestImages }
Write-Output "IMAGE: $image"
Write-Output "SHA256: $digest"
Write-Output "Experimental Pi 5 image. Filesystem verified. $($piProfile.HardwareEvidence) This build awaits its own hardware check."
