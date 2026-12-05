[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    $directory=(New-Item -ItemType Directory -Force -Path 'build/enterprise-host').FullName
    $app=Join-Path $directory 'enterprise-host.exe'
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Iinclude tests/enterprise_host.c drivers/storage/block.c drivers/storage/md_block.c lib/synth.c -o $app
    if ($LASTEXITCODE) { throw 'Enterprise host test compilation failed' }
    & $app
    if ($LASTEXITCODE) { throw 'Enterprise host tests failed' }
} finally { Pop-Location }
