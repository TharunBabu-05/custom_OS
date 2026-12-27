[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe',
      [string]$OpenSsl='C:/Program Files/Git/usr/bin/openssl.exe')
# PKIX path validation (task 590): OpenSSL-made chains through x509_verify_path.
$ErrorActionPreference='Stop'
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    New-Item -ItemType Directory -Force build/x509-path | Out-Null
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Iinclude tests/x509_path_host.c `
        lib/pinned_cert.c lib/sigverify.c lib/sha384.c lib/ecdsa.c lib/p256.c lib/trust_time.c lib/crypto.c `
        lib/sha256.c lib/rsa_verify.c -o build/x509-path/x509-path.exe
    if ($LASTEXITCODE) { throw 'Path validation test compilation failed' }
    & python scripts/x509-path-cases.py --binary build/x509-path/x509-path.exe --openssl $OpenSsl
    if ($LASTEXITCODE) { throw 'Path validation cases failed' }
} finally { Pop-Location }
