[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
. "$PSScriptRoot/disk-image-backups.ps1"
$root=Join-Path $ProjectRoot 'build'
$work=Get-ArtifactPath (Join-Path $root ('v6-write-tests-'+[guid]::NewGuid().ToString('N'))) $root
$tree=Join-Path $work 'source'
$exe=Join-Path $work 'test.exe'
$image=Join-Path $work 'data.v6extents'
$null=New-Item -ItemType Directory -Path $tree
Push-Location $ProjectRoot
try {
    [IO.File]::WriteAllText((Join-Path $tree 'cut32.txt'),'before-cut')
    [IO.File]::WriteAllText((Join-Path $tree 'keep'),'unchanged')
    $initial=& "$PSScriptRoot/data-v6-extents.ps1" -Image $image -Tree $tree
    if ($initial.Generation -ne 1) { throw 'Unexpected v6 write fixture generation' }
    $sources=@('tests/data_extents_host.c','filesystem/data_extents.c','filesystem/persist.c',
        'drivers/storage/block.c','lib/sha256.c')
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Iinclude @sources -o $exe
    if ($LASTEXITCODE) { throw 'v6 write test compilation failed' }
    & $exe $image
    if ($LASTEXITCODE) { throw 'v6 write tests failed' }
} finally {
    Pop-Location
    $resolved=Get-ArtifactPath $work $root
    Remove-Item -LiteralPath $resolved -Recurse -Force
}
