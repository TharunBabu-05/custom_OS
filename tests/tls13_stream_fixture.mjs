import fs from 'node:fs';
import net from 'node:net';
import tls from 'node:tls';
import {spawn} from 'node:child_process';
import {once} from 'node:events';
import assert from 'node:assert/strict';
import https from 'node:https';

const [app, root, leaf, chain, leafDer, intermediateDer, keyBin] = process.argv.slice(2);
const message = Buffer.from('interop TLS check\0');
const options = {minVersion: 'TLSv1.3', maxVersion: 'TLSv1.3',
    ciphers: 'TLS_AES_128_GCM_SHA256', ecdhCurve: 'prime256v1'};
const aes256 = 'TLS_AES_256_GCM_SHA384';

async function listen(server) {
    server.listen(0, '127.0.0.1');
    await once(server, 'listening');
    return server.address().port;
}
async function bridge(socket, args) {
    const child = spawn(app, args, {windowsHide: true, stdio: ['pipe', 'pipe', 'pipe']});
    let diagnostics = '';
    child.stderr.setEncoding('utf8').on('data', text => { diagnostics += text; });
    child.stdin.on('error', () => socket.destroy());
    socket.on('error', () => child.kill());
    socket.pipe(child.stdin);
    child.stdout.pipe(socket);
    const [status] = await once(child, 'close');
    socket.destroy();
    return {status, diagnostics};
}

if (app === 'https') {
    const [, keyFile, certFile, ciphers, ecdhCurve, sigalgs] = process.argv.slice(2);
    const server = https.createServer({...options, key: fs.readFileSync(keyFile), cert: fs.readFileSync(certFile),
        ciphers, ecdhCurve, sigalgs}, (request, response) => {
        const cipher = request.socket.getCipher().standardName;
        response.writeHead(200, {'Content-Type': 'text/plain', Connection: 'close'});
        response.end(`OurOS reference HTTPS ${cipher}\n`);
        console.log(`HTTPS served ${cipher} ${request.headers.host}`);
    });
    console.log(`PORT ${await listen(server)}`);
    process.stdin.resume();
    process.stdin.on('end', () => server.close());
} else {
const limit = setTimeout(() => {
    console.error('TLS interop timed out');
    process.exit(1);
}, 60000);
async function client(test) {
    const {label, key = leaf, cert = chain, anchor = root, hostname = 'fixture.test',
        ciphers = options.ciphers, ecdhCurve = options.ecdhCurve, sigalgs, now = 'now',
        expected, mode = 'normal', status = 0} = test;
    let received = 0;
    let cipher;
    const input = tls.createServer({...options, ciphers, ecdhCurve, sigalgs, key: fs.readFileSync(key),
        cert: fs.readFileSync(cert)}, socket => {
        cipher = socket.getCipher().standardName;
        socket.on('data', chunk => { received += chunk.length; });
        socket.on('error', () => socket.destroy());
        socket.pipe(socket);
    });
    try {
        const port = await listen(input);
        const result = await bridge(net.connect(port, '127.0.0.1'), ['client', anchor, hostname, now, mode]);
        assert.equal(result.status, status, `${label}: ${result.diagnostics}`);
        if (expected) {
            assert.match(result.diagnostics, expected);
            assert.equal(cipher, ciphers);
            assert.equal(received, message.length);
        } else {
            assert.equal(received, 0, `${label}: unexpected application data`);
        }
        console.log(`PASS: ${label} ${result.diagnostics.trim()}`);
    } finally { input.close(); }
}

try {
    await client({label: 'P-256 AES-128-GCM baseline', expected: /suite=1301 group=23 signature=0403/});
    await client({label: 'X25519 AES-128-GCM', ecdhCurve: 'X25519', expected: /suite=1301 group=29 signature=0403/});
    const rsa = {key: 'rsa-leaf.key', cert: 'rsa-chain.pem', anchor: 'rsa-root.der', sigalgs: 'rsa_pss_rsae_sha256'};
    await client({...rsa, label: 'RSA chain and RSA-PSS', expected: /suite=1301 group=23 signature=0804/});
    await client({...rsa, label: 'RSA, X25519 and AES-256-GCM', ciphers: aes256, ecdhCurve: 'X25519',
        expected: /suite=1302 group=29 signature=0804/});
    await client({...rsa, label: 'tampered AES-256-GCM record', ciphers: aes256, ecdhCurve: 'X25519',
        mode: 'damage', status: 5, expected: /suite=1302 group=29 signature=0804/});
    await client({label: 'unsupported suite rejection', ciphers: 'TLS_CHACHA20_POLY1305_SHA256', status: 3});
    await client({label: 'hostname rejection', hostname: 'wrong.test', status: 3});
    await client({label: 'unknown issuer rejection', ...rsa, anchor: root, status: 3});
    await client({label: 'invalid intermediate CA rejection', cert: 'badchain.pem', status: 3});
    await client({label: 'future-dated chain rejection', now: '946684800', status: 3});
    await client({label: 'expired chain rejection', now: '2493072000', status: 3});
    await client({label: 'unset UTC rejection', now: '0', status: 3});

    let childExit;
    const output = net.createServer(socket => { childExit = bridge(socket, ['server', leafDer, intermediateDer, keyBin]); });
    const outputPort = await listen(output);
    const peer = tls.connect({...options, host: '127.0.0.1', port: outputPort,
        ca: fs.readFileSync(root.replace(/\.der$/, '.pem')), servername: 'fixture.test'});
    await once(peer, 'secureConnect');
    peer.write(message);
    const parts = [];
    for await (const part of peer) parts.push(part);
    const {status: serverStatus} = await childExit;
    output.close();
    if (serverStatus || !Buffer.concat(parts).equals(message)) throw new Error(`TLS server checks failed (${serverStatus})`);
    console.log('PASS: TLS 1.3 application records in both directions against OpenSSL, ordered intermediate chain and hostname rejection.');
    clearTimeout(limit);
} catch (error) {
    console.error(error);
    process.exit(1);
}
}
