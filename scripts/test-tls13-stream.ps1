[CmdletBinding()]
param([string]$HostCompiler='C:/msys64/mingw64/bin/gcc.exe',
      [string]$OpenSsl='C:/Program Files/Git/usr/bin/openssl.exe',[switch]$KeepFixture)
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
        lib/trust_time.c lib/aes_gcm.c lib/aes.c lib/crypto.c lib/sha256.c -lbcrypt -o (Join-Path $out 'peer.exe')
    if ($LASTEXITCODE) { throw 'TLS stream fixture failed to compile' }
    Push-Location $out
    try {
        @('basicConstraints=critical,CA:TRUE,pathlen:0','keyUsage=critical,keyCertSign,cRLSign',
          'subjectKeyIdentifier=hash','authorityKeyIdentifier=keyid:always') | Set-Content -Encoding ASCII intermediate.cnf
        @('basicConstraints=critical,CA:FALSE','keyUsage=critical,digitalSignature','extendedKeyUsage=serverAuth',
          'subjectAltName=DNS:fixture.test','subjectKeyIdentifier=hash','authorityKeyIdentifier=keyid:always') |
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
        & node -e "const f=require('node:fs'); const d=require('node:crypto').createPrivateKey(f.readFileSync('leaf.key')).export({format:'jwk'}).d; f.writeFileSync('key.bin',Buffer.from(d,'base64url'))"
        if ($LASTEXITCODE) { throw 'Could not extract the fixture private scalar' }
        & node $fixture (Join-Path $out 'peer.exe') root.der leaf.key chain.pem leaf.der intermediate.der key.bin
        if ($LASTEXITCODE) { throw 'TLS interop test failed' }
        if ($KeepFixture) {
            $chain=[IO.File]::ReadAllBytes((Join-Path $out 'leaf.der')) + [IO.File]::ReadAllBytes((Join-Path $out 'intermediate.der'))
            [IO.File]::WriteAllBytes((Join-Path $out 'QTESTCHN.DER'),$chain)
            Copy-Item root.der QTESTRCA.DER
            Copy-Item key.bin QTESTKEY.BIN
            Write-Output "FIXTURE: $out"
        }
    } finally { Pop-Location }
} finally { Pop-Location }
