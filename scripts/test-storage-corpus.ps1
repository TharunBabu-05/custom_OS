[CmdletBinding()]
param([Parameter(Mandatory)][string]$HostCompiler)
$ErrorActionPreference='Stop'
Push-Location (Split-Path $PSScriptRoot -Parent)
try {
    $work='build/storage-corpus'
    New-Item -ItemType Directory -Force $work | Out-Null
    python -c "import runpy, sys; from pathlib import Path; sys.path.insert(0, 'scripts'); Path(sys.argv[1]).write_bytes(runpy.run_path('scripts/test-enterprise-qemu.py')['iso_fixture']())" "$work/fixture.iso"
    if ($LASTEXITCODE) { throw 'ISO fixture generation failed' }
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Iinclude tests/storage_corpus_host.c `
        filesystem/ourfs_v7.c filesystem/fat32.c filesystem/iso9660.c filesystem/fuse.c drivers/storage/block.c `
        drivers/storage/partition.c lib/sha256.c lib/compress.c lib/crypto.c -o "$work/storage-corpus.exe"
    if ($LASTEXITCODE) { throw 'Storage corpus compilation failed' }
    & "./$work/storage-corpus.exe" "$work/fixture.iso"
    if ($LASTEXITCODE) { throw 'Storage corpus failed' }
} finally { Pop-Location }
