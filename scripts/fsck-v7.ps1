[CmdletBinding()]
param([Parameter(Mandatory=$true)][string]$Image,
      [Parameter(Mandatory=$true)][uint64]$JournalLba,
      [Parameter(Mandatory=$true)][uint64]$HomeFirstLba,
      [Parameter(Mandatory=$true)][uint64]$HomeSectors,
      [ValidateRange(2,57)][uint32]$JournalSectors=9,[uint64]$VolumeLba,
      [switch]$Replay,[switch]$Repair,
      [uint32]$Inode,[uint64]$Block,[string]$Quota,
      [string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
$imageFile=(Resolve-Path -LiteralPath $Image).Path
Push-Location $ProjectRoot
$exe=$null
try {
    $directory=Join-Path $ProjectRoot 'build/journal-tests'
    New-Item -ItemType Directory -Force $directory | Out-Null
    $exe=Join-Path $directory ("fsck-v7-"+[guid]::NewGuid().ToString('N')+".exe")
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Iinclude scripts/fsck-v7.c filesystem/ourfs_v7.c drivers/storage/block.c lib/sha256.c lib/compress.c -o $exe
    if ($LASTEXITCODE) { throw 'fsck-v7 compilation failed' }
    $mode=@('--journal-sectors',$JournalSectors)
    if ($PSBoundParameters.ContainsKey('VolumeLba')) { $mode+=@('--volume',$VolumeLba) }
    if ($Replay) { $mode+='--replay' }
    if ($Repair) { $mode+='--repair' }
    if ($PSBoundParameters.ContainsKey('Inode')) { $mode+=@('--inode',$Inode) }
    if ($PSBoundParameters.ContainsKey('Block')) { $mode+=@('--block',$Block) }
    if ($Quota) { $mode+=@('--quota',$Quota) }
    & (Resolve-Path -LiteralPath $exe).Path $imageFile $JournalLba $HomeFirstLba $HomeSectors @mode
    if ($LASTEXITCODE) { throw 'fsck-v7 rejected the journal' }
} finally {
    if ($exe -and (Test-Path -LiteralPath $exe)) { Remove-Item -LiteralPath $exe }
    Pop-Location
}
