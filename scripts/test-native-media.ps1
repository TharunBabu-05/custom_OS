[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    $out=(New-Item -ItemType Directory -Force build/native-media-tests).FullName
    foreach ($suite in @(
        @('pcm','tests/pcm_mix_host.c','user/runtime/wave_mix.c'),
        @('http','tests/http_download_host.c','lib/http_download.c')
    )) {
        $program=Join-Path $out ($suite[0]+'.exe')
        & $HostCompiler -std=c11 -Wall -Wextra -Werror -O2 -Iinclude $suite[1] $suite[2] -o $program
        if ($LASTEXITCODE) { throw "Native $($suite[0]) build failed" }
        & $program
        if ($LASTEXITCODE) { throw "Native $($suite[0]) tests failed" }
    }
} finally { Pop-Location }
