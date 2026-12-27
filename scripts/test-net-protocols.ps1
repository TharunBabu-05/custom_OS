[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe')
$ErrorActionPreference='Stop'
Push-Location (Split-Path $PSScriptRoot -Parent)
try {
    New-Item -ItemType Directory -Force build/net-protocols | Out-Null
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Iinclude tests/net_protocols_host.c `
        lib/http1.c lib/http2.c lib/websocket.c network/dns.c network/firewall.c network/ip_route.c network/ipv6.c network/sntp.c network/tcp.c network/udp.c `
        lib/password.c lib/crypto.c lib/sha256.c `
        -o build/net-protocols/test.exe
    if ($LASTEXITCODE) { throw 'Network protocol tests failed to compile' }
    & ./build/net-protocols/test.exe
    if ($LASTEXITCODE) { throw 'Network protocol tests failed' }
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Iinclude tests/chacha_aead_host.c `
        lib/chacha_aead.c lib/crypto.c lib/sha256.c -o build/net-protocols/chacha.exe
    if ($LASTEXITCODE) { throw 'ChaCha20-Poly1305 vector failed to compile' }
    & ./build/net-protocols/chacha.exe
    if ($LASTEXITCODE) { throw 'ChaCha20-Poly1305 vector failed' }
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Wmissing-prototypes -Iinclude tests/wireguard_host.c `
        lib/wireguard.c lib/blake2s.c lib/x25519.c lib/chacha_aead.c lib/crypto.c lib/sha256.c -o build/net-protocols/wireguard.exe
    if ($LASTEXITCODE) { throw 'WireGuard host tests failed to compile' }
    & ./build/net-protocols/wireguard.exe
    if ($LASTEXITCODE) { throw 'WireGuard host tests failed' }
    & python scripts/wireguard-reference.py --check tests/wireguard_host.c
    if ($LASTEXITCODE) { throw 'WireGuard vectors differ from the Python reference' }
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Iinclude tests/hv_nat_host.c `
        network/hv_nat.c -o build/net-protocols/hvnat.exe
    if ($LASTEXITCODE) { throw 'OurHV NAT host tests failed to compile' }
    & ./build/net-protocols/hvnat.exe
    if ($LASTEXITCODE) { throw 'OurHV NAT host tests failed' }
} finally { Pop-Location }
