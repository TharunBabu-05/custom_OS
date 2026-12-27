[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe',
      [string]$OpenSsl='C:/Program Files/Git/usr/bin/openssl.exe',[switch]$KeepFixture,[switch]$Qemu)
$ErrorActionPreference='Stop'
$project=Split-Path $PSScriptRoot -Parent
$out=Join-Path $project ('build/tls13-stream-'+[guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $out | Out-Null
$fixture=Join-Path $project 'tests/tls13_stream_fixture.mjs'
function Invoke-OpenSsl([string[]]$Arguments) {
    $ErrorActionPreference='Continue'
    $details=& $OpenSsl @Arguments 2>&1
    if ($LASTEXITCODE) { throw "OpenSSL failed while generating the TLS fixture ($($Arguments[0]))`n$details" }
}
Push-Location $project
try {
    & $HostCompiler -std=c11 -O2 -Wall -Wextra -Werror -Iinclude tests/tls13_stream_host.c `
        lib/tls13_client.c lib/tls13_auth.c lib/tls13_keys.c lib/pinned_cert.c lib/ecdsa.c lib/p256.c `
        lib/trust_time.c lib/aes_gcm.c lib/aes.c lib/chacha_aead.c lib/crypto.c lib/sha256.c lib/rsa_verify.c lib/sha384.c lib/sigverify.c lib/x25519.c -lbcrypt -o (Join-Path $out 'peer.exe')
    if ($LASTEXITCODE) { throw 'TLS stream fixture failed to compile' }
    & (Join-Path $out 'peer.exe') vectors
    if ($LASTEXITCODE) { throw 'TLS cryptographic vectors failed' }
    Push-Location $out
    try {
        @('basicConstraints=critical,CA:TRUE,pathlen:0','keyUsage=critical,keyCertSign,cRLSign',
          'subjectKeyIdentifier=hash','authorityKeyIdentifier=keyid:always') | Set-Content -Encoding ASCII intermediate.cnf
        @('basicConstraints=critical,CA:FALSE','keyUsage=critical,digitalSignature','extendedKeyUsage=serverAuth',
          'subjectAltName=DNS:fixture.test,DNS:peer.fixture.test,DNS:*.wild.fixture.test','subjectKeyIdentifier=hash','authorityKeyIdentifier=keyid:always') |
            Set-Content -Encoding ASCII leaf.cnf
        Invoke-OpenSsl @('req','-new','-x509','-newkey','ec','-pkeyopt','ec_paramgen_curve:prime256v1',
            '-sha256','-days','2','-nodes','-subj','/CN=OurOS Fixture Root','-keyout','root.key','-out','root.pem',
            '-addext','basicConstraints=critical,CA:TRUE,pathlen:1','-addext','keyUsage=critical,keyCertSign,cRLSign')
        Invoke-OpenSsl @('req','-new','-newkey','ec','-pkeyopt','ec_paramgen_curve:prime256v1','-nodes',
            '-subj','/CN=OurOS Fixture Intermediate','-keyout','intermediate.key','-out','intermediate.csr')
        Invoke-OpenSsl @('x509','-req','-sha256','-days','2','-in','intermediate.csr','-CA','root.pem',
            '-CAkey','root.key','-set_serial','2','-extfile','intermediate.cnf','-out','intermediate.pem')
        Invoke-OpenSsl @('req','-new','-newkey','ec','-pkeyopt','ec_paramgen_curve:prime256v1','-nodes',
            '-subj','/CN=fixture.test','-keyout','leaf.key','-out','leaf.csr')
        Invoke-OpenSsl @('x509','-req','-sha256','-days','2','-in','leaf.csr','-CA','intermediate.pem',
            '-CAkey','intermediate.key','-set_serial','3','-extfile','leaf.cnf','-out','leaf.pem')
        foreach ($name in @('root','intermediate','leaf')) {
            Invoke-OpenSsl @('x509','-in',"$name.pem",'-outform','DER','-out',"$name.der")
        }
        [IO.File]::WriteAllText((Join-Path $out 'chain.pem'),((Get-Content leaf.pem -Raw)+(Get-Content intermediate.pem -Raw)))
        Invoke-OpenSsl @('x509','-req','-sha256','-days','2','-in','intermediate.csr','-CA','root.pem',
            '-CAkey','root.key','-set_serial','4','-extfile','leaf.cnf','-out','badintermediate.pem')
        [IO.File]::WriteAllText((Join-Path $out 'badchain.pem'),((Get-Content leaf.pem -Raw)+(Get-Content badintermediate.pem -Raw)))
        Invoke-OpenSsl @('req','-new','-x509','-newkey','rsa:2048','-sha256','-days','2','-nodes',
            '-subj','/CN=OurOS RSA Fixture Root','-keyout','rsa-root.key','-out','rsa-root.pem',
            '-addext','basicConstraints=critical,CA:TRUE,pathlen:1','-addext','keyUsage=critical,keyCertSign,cRLSign')
        $issuer='rsa-root'
        $serial=5
        foreach ($entry in @(@{Name='rsa-intermediate';Subject='OurOS RSA Intermediate';Extensions='intermediate.cnf'},
                              @{Name='rsa-leaf';Subject='fixture.test';Extensions='leaf.cnf'})) {
            $name=$entry.Name
            Invoke-OpenSsl @('req','-new','-newkey','rsa:2048','-nodes','-subj',("/CN="+$entry.Subject),
                '-keyout',"$name.key",'-out',"$name.csr")
            Invoke-OpenSsl @('x509','-req','-sha256','-days','2','-in',"$name.csr",'-CA',"$issuer.pem",
                '-CAkey',"$issuer.key",'-set_serial',"$serial",'-extfile',$entry.Extensions,'-out',"$name.pem")
            $issuer=$name
            ++$serial
        }
        Invoke-OpenSsl @('x509','-in','rsa-root.pem','-outform','DER','-out','rsa-root.der')
        [IO.File]::WriteAllText((Join-Path $out 'rsa-chain.pem'),((Get-Content rsa-leaf.pem -Raw)+(Get-Content rsa-intermediate.pem -Raw)))
        [IO.File]::WriteAllText((Join-Path $out 'rsa-message.bin'),'OurOS RSA fixture',[Text.Encoding]::ASCII)
        Invoke-OpenSsl @('dgst','-sha256','-sign','rsa-leaf.key','-sigopt','rsa_padding_mode:pss',
            '-sigopt','rsa_pss_saltlen:digest','-out','rsa-pss.bin','rsa-message.bin')
        Invoke-OpenSsl @('dgst','-sha256','-sign','rsa-leaf.key','-out','rsa-v15.bin','rsa-message.bin')
        & node -e "const f=require('node:fs'); const n=require('node:crypto').createPrivateKey(f.readFileSync('rsa-leaf.key')).export({format:'jwk'}).n; f.writeFileSync('modulus.bin',Buffer.from(n,'base64url'))"
        if ($LASTEXITCODE) { throw 'Could not extract the fixture RSA modulus' }
        & (Join-Path $out 'peer.exe') rsa modulus.bin rsa-pss.bin rsa-v15.bin
        if ($LASTEXITCODE) { throw 'RSA verification vectors failed' }
        & node -e "const f=require('node:fs'); const d=require('node:crypto').createPrivateKey(f.readFileSync('leaf.key')).export({format:'jwk'}).d; f.writeFileSync('key.bin',Buffer.from(d,'base64url'))"
        if ($LASTEXITCODE) { throw 'Could not extract the fixture private scalar' }
        & node $fixture (Join-Path $out 'peer.exe') root.der leaf.key chain.pem leaf.der intermediate.der key.bin
        if ($LASTEXITCODE) { throw 'TLS interop test failed' }
        # Client certificates in both directions against Python's OpenSSL (task 590).
        & python (Join-Path $PSScriptRoot 'tls-client-cert-cases.py') --peer (Join-Path $out 'peer.exe') --openssl $OpenSsl
        if ($LASTEXITCODE) { throw 'TLS client certificate cases failed' }
        if ($Qemu) {
            & python (Join-Path $PSScriptRoot 'test-tls13-qemu.py') $out
            if ($LASTEXITCODE) { throw 'QEMU TLS interop test failed' }
        }
        if ($KeepFixture) {
            $chain=[IO.File]::ReadAllBytes((Join-Path $out 'leaf.der')) + [IO.File]::ReadAllBytes((Join-Path $out 'intermediate.der'))
            [IO.File]::WriteAllBytes((Join-Path $out 'QTESTCHN.DER'),$chain)
            Copy-Item root.der QTESTRCA.DER
            Copy-Item key.bin QTESTKEY.BIN
            Write-Output "FIXTURE: $out"
        }
    } finally { Pop-Location }
} finally {
    Pop-Location
    if (!$KeepFixture) {
        Get-ChildItem -LiteralPath $out -File | Remove-Item
        Remove-Item -LiteralPath $out
    }
}
