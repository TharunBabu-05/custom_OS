[CmdletBinding()]
param([Parameter(Mandatory)][string]$HostCompiler,[Parameter(Mandatory)][string]$Image)
$ErrorActionPreference='Stop'
Push-Location (Split-Path $PSScriptRoot -Parent)
try {
    $compiler=(Resolve-Path -LiteralPath $HostCompiler).Path
    $disk=(Resolve-Path -LiteralPath $Image).Path
    foreach ($fixture in @('dns','net-protocols','tls13-stream','ourfs-v7','storage','ssh','package','security-corpus','storage-corpus')) {
        Write-Output "PARSER CORPUS: $fixture"
        if ($fixture -eq 'ssh') {
            python scripts/test-ssh-interop.py --vectors-only --host-compiler $compiler
        } elseif ($fixture -eq 'storage') {
            & "$PSScriptRoot/test-storage.ps1" -HostCompiler $compiler -Image $disk
        } else {
            & "$PSScriptRoot/test-$fixture.ps1" -HostCompiler $compiler
        }
        if ($LASTEXITCODE -ne 0) { throw "Parser corpus failed: $fixture (exit $LASTEXITCODE)" }
    }
} finally { Pop-Location }
