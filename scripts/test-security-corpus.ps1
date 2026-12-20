[CmdletBinding()]
param([Parameter(Mandatory)][string]$HostCompiler)
$ErrorActionPreference='Stop'
Push-Location (Split-Path $PSScriptRoot -Parent)
try {
    $out='build/security-corpus'
    New-Item -ItemType Directory -Force $out | Out-Null
    $compiler=(Resolve-Path -LiteralPath $HostCompiler).Path
    $tag=[guid]::NewGuid().ToString('N')
    $binary=Join-Path $out "corpus-$tag.exe"
    & $compiler -std=c11 -O2 -Wall -Wextra -Werror -Iinclude -Iuser/runtime tests/security_corpus_host.c network/dns.c user/runtime/ustar.c -o $binary
    if ($LASTEXITCODE) { throw 'Security corpus compilation failed' }
    $pending=Join-Path $out "last-input-$tag.bin"
    & $binary $pending
    if ($LASTEXITCODE) { throw "Security corpus failed. Replay using $binary --replay $pending" }
} finally { Pop-Location }
