[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
$ErrorActionPreference='Stop'
. "$PSScriptRoot/windows-tools.ps1"
Push-Location $ProjectRoot
try {
    $out='build/package-trust-tests'
    New-Item -ItemType Directory -Force $out | Out-Null
    $sources=@('tests/package_trust_host.c','kernel/core/package_trust.c','lib/ecdsa.c','lib/p256.c','lib/pinned_cert.c',
        'lib/trust_time.c','lib/rsa_verify.c','lib/sha384.c','lib/sigverify.c','lib/crypto.c','lib/sha256.c')
    $flags=@('-std=c11','-O2','-Wall','-Wextra','-Werror','-Iinclude','-Ikernel/core')
    & $HostCompiler @flags @sources -o "$out/unanchored.exe"
    if ($LASTEXITCODE) { throw 'Package trust test compilation failed' }
    & "./$out/unanchored.exe"
    if ($LASTEXITCODE) { throw 'Package trust tests failed' }
    # Pin key A (RFC 6979 A.2.5 public key) into the anchored build, exactly as
    # build.ps1 -PackageTrustPin would.
    $public='60FED4BA255A9D31C961EB74C6356D68C049B8923B61FA6CE669622E60F29FB67903FE1008B8BC99A41AE9E95628BC64F2F1B20C2D7E9F5177A3C294D4462299'
    [byte[]]$bytes=for ($i=0;$i -lt 128;$i+=2) { [Convert]::ToByte($public.Substring($i,2),16) }
    $sha=[Security.Cryptography.SHA256]::Create()
    try { $pin=$sha.ComputeHash($bytes) } finally { $sha.Dispose() }
    $row='{'+(($pin | ForEach-Object { '0x{0:x2}' -f $_ }) -join ',')+'}'
    [IO.File]::WriteAllText((Join-Path $ProjectRoot "$out/package-anchors.h"),
        "static const unsigned char builtin_package_pins[][32]={$row};`nenum { BUILTIN_PACKAGE_PINS=1 };`n",[Text.Encoding]::ASCII)
    & $HostCompiler @flags '-DOUROS_PACKAGE_ANCHOR_HEADER' "-I$out" @sources -o "$out/anchored.exe"
    if ($LASTEXITCODE) { throw 'Anchored package trust test compilation failed' }
    & "./$out/anchored.exe"
    if ($LASTEXITCODE) { throw 'Anchored package trust tests failed' }
} finally { Pop-Location }
