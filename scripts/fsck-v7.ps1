[CmdletBinding()]
param([Parameter(Mandatory=$true)][string]$Image,
      [Parameter(Mandatory=$true)][uint64]$JournalLba,
      [Parameter(Mandatory=$true)][uint64]$HomeFirstLba,
      [Parameter(Mandatory=$true)][uint64]$HomeSectors,
      [ValidateRange(2,57)][uint32]$JournalSectors=9,[uint64]$VolumeLba,
      [switch]$Replay,[switch]$Repair,
      [string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
$imageFile=(Resolve-Path -LiteralPath $Image).Path
Push-Location $ProjectRoot
try {
    $exe='build/journal-tests/fsck-v7.exe'
    New-Item -ItemType Directory -Force (Split-Path $exe -Parent) | Out-Null
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Iinclude scripts/fsck-v7.c filesystem/ourfs_v7.c drivers/storage/block.c lib/sha256.c -o $exe
    if ($LASTEXITCODE) { throw 'fsck-v7 compilation failed' }
    $mode=@('--journal-sectors',$JournalSectors)
    if ($PSBoundParameters.ContainsKey('VolumeLba')) { $mode+=@('--volume',$VolumeLba) }
    if ($Replay) { $mode+='--replay' }
    if ($Repair) { $mode+='--repair' }
    & (Resolve-Path -LiteralPath $exe).Path $imageFile $JournalLba $HomeFirstLba $HomeSectors @mode
    if ($LASTEXITCODE) { throw 'fsck-v7 rejected the journal' }
} finally { Pop-Location }
