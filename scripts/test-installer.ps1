[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/app-tests | Out-Null
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -DOUROS_HOST_TEST -Iinclude `
        tests/installer_host.c kernel/core/installer.c filesystem/fat32.c drivers/storage/partition.c filesystem/ourfs_v7.c `
        drivers/storage/block.c lib/sha256.c lib/compress.c lib/crypto.c lib/ecdsa.c lib/p256.c lib/pinned_cert.c lib/trust_time.c lib/rsa_verify.c lib/sha384.c lib/sigverify.c `
        -o build/app-tests/test-installer.exe
    if ($LASTEXITCODE -ne 0) { throw 'Installer host test compilation failed' }
    & ./build/app-tests/test-installer.exe
    if ($LASTEXITCODE -ne 0) { throw 'Installer host tests failed' }
} finally { Pop-Location }
