
[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    $out=(New-Item -ItemType Directory -Force build/desktop-check).FullName
    $exe=Join-Path $out 'desktop-graphics-host.exe'
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Iinclude tests/desktop_graphics_host.c lib/gfx3d.c lib/ui.c lib/vector_path.c -o $exe
    if ($LASTEXITCODE) { throw 'Desktop graphics host compilation failed' }
    & $exe
    if ($LASTEXITCODE) { throw 'Desktop graphics host test failed' }
} finally { Pop-Location }
