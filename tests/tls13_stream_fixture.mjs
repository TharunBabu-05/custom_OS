import fs from 'node:fs';
import net from 'node:net';
import tls from 'node:tls';
import {spawn} from 'node:child_process';
import {once} from 'node:events';
import assert from 'node:assert/strict';
import https from 'node:https';
import http2 from 'node:http2';

const [app, root, leaf, chain, leafDer, intermediateDer, keyBin] = process.argv.slice(2);
const message = Buffer.from('interop TLS check\0');
const options = {minVersion: 'TLSv1.3', maxVersion: 'TLSv1.3',
    ciphers: 'TLS_AES_128_GCM_SHA256', ecdhCurve: 'prime256v1'};
const aes256 = 'TLS_AES_256_GCM_SHA384';

async function listen(server, address = '127.0.0.1') {
    server.listen(0, address);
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

if (app === 'h2') {
    const [, keyFile, certFile, ciphers, ecdhCurve, sigalgs, address] = process.argv.slice(2);
    const sessions = new Map();
    const server = http2.createSecureServer({...options, key: fs.readFileSync(keyFile),
        cert: fs.readFileSync(certFile), ciphers, ecdhCurve, sigalgs});
    server.on('stream', (stream, headers) => {
        stream.on('error', () => {});
        const path = headers[':path'];
        const session = stream.session;
        if (!sessions.has(session)) {
            sessions.set(session, []);
            session.once('close', () => sessions.delete(session));
        }
        const pair = sessions.get(session);
        pair.push({path, stream});
        if (pair.length !== 2) return;
        assert.equal(session.alpnProtocol, 'h2');
        assert.equal(pair[0].stream.id, 1);
        assert.equal(pair[1].stream.id, 3);
        for (const item of [...pair].reverse()) {
            if (item.path === '/reset') {
                item.stream.close(http2.constants.NGHTTP2_CANCEL);
                continue;
            }
            const body = Buffer.alloc(80 * 1024, item.path === '/one' ? 65 : 66);
            item.stream.respond({':status': 200, 'content-length': body.length, 'x-fixture': 'multiplexed reference response'});
            item.stream.end(body);
        }
        console.log('H2 observed two streams on one TLS connection');
    });
    console.log('PORT ' + await listen(server, address));
    process.stdin.resume();
    process.stdin.once('end', () => process.exit(0));
} else if (app === 'https') {
    const [, keyFile, certFile, ciphers, ecdhCurve, sigalgs, address] = process.argv.slice(2);
    let requests = 0;
    const interrupted = new Set();
    const server = https.createServer({...options, key: fs.readFileSync(keyFile), cert: fs.readFileSync(certFile),
        ciphers, ecdhCurve, sigalgs, keepAliveTimeout: 90000, ALPNProtocols: ['http/1.1']}, (request, response) => {
        const cipher = request.socket.getCipher().standardName;
        if (request.socket.alpnProtocol !== 'http/1.1') {
            response.writeHead(400, {'Content-Length': 0, Connection: 'close'}).end();
            return;
        }
        const url = new URL(request.url, 'https://fixture.test');
        if (url.pathname==='/download' || url.pathname==='/changed') {
            const body=Buffer.alloc(8192, 65);
            const changing=url.pathname==='/changed';
            const etag='"download-v2"';
            if (!interrupted.has(url.pathname)) {
                interrupted.add(url.pathname);
                response.writeHead(200, {'Content-Length': body.length, ETag: changing ? '"download-v1"' : etag});
                response.write(Buffer.alloc(2048, changing ? 66 : 65), () => {
                    setTimeout(() => response.socket?.destroy(), 150);
                });
                return;
            }
            const match=/^bytes=(\d+)-$/.exec(request.headers.range || '');
            if (match && request.headers['if-range']===etag) {
                const first=Number(match[1]);
                if (first>0 && first<body.length) {
                    response.writeHead(206, {'Content-Length':body.length-first,
                        'Content-Range':`bytes ${first}-${body.length-1}/${body.length}`,ETag:etag,Connection:'close'});
                    response.end(body.subarray(first));
                    console.log('DOWNLOAD resumed '+first);
                    return;
                }
            }
            response.writeHead(200, {'Content-Length':body.length,ETag:etag,Connection:'close'}).end(body);
            console.log('DOWNLOAD restarted');
            return;
        }
        if (url.pathname === '/redirect' || url.pathname === '/cross' || url.pathname === '/loop' || url.pathname === '/downgrade') {
            const path = url.pathname;
            const location = path === '/redirect' ? '/check' : path === '/loop' ? '/loop' :
                path === '/downgrade' ? 'http://fixture.test/check' :
                    `https://peer.fixture.test:${Number(url.searchParams.get('port'))}/check`;
            response.writeHead(302, {Location: location, 'Content-Length': 0}).end();
            return;
        }
        if (url.pathname === '/large') {
            requests++;
            const fixed = requests%2 === 1;
            if (fixed) response.setHeader('Content-Length', 2*1024*1024);
            else response.setHeader('Transfer-Encoding', 'chunked');
            response.setHeader('Connection', request.headers.connection);
            response.end(Buffer.alloc(fixed ? 2*1024*1024 : 64*1024, fixed ? 65 : 66));
            console.log(`Large body served ${requests} ${request.socket.remotePort}`);
            return;
        }
        if (url.pathname === '/resume') {
            const reused = request.socket.isSessionReused();
            const body = reused ? 'Resumed TLS\n' : 'Full TLS\n';
            response.writeHead(200, {'Content-Length': Buffer.byteLength(body), Connection: 'close'}).end(body);
            return;
        }
        if (url.pathname === '/short' || url.pathname === '/conflict') {
            response.setHeader('Content-Length', 20);
            response.setHeader('Connection', 'close');
            if (url.pathname === '/conflict') response.setHeader('Transfer-Encoding', 'chunked');
            response.end('short\n');
            return;
        }
        response.writeHead(200, {'Content-Type': 'text/plain', Connection: 'close'});
        response.end(`OurOS reference HTTPS ${cipher}\n`);
        console.log(`HTTPS served ${cipher} ${request.headers.host}`);
    });
    console.log(`PORT ${await listen(server, address)}`);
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
        expected, mode = 'normal', status = 0, alpn} = test;
    let received = 0;
    let cipher;
    const input = tls.createServer({...options, ciphers, ecdhCurve, sigalgs, ALPNProtocols: alpn, key: fs.readFileSync(key),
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
            assert.match(result.diagnostics, alpn ? /ALPN=http\/1\.1/ : /ALPN=none/);
        } else {
            assert.equal(received, 0, `${label}: unexpected application data`);
        }
        console.log(`PASS: ${label} ${result.diagnostics.trim()}`);
    } finally { input.close(); }
}

try {
    await client({label: 'P-256 AES-128-GCM baseline', expected: /suite=1301 group=23 signature=0403/});
    await client({label: 'HTTP/1.1 ALPN client', alpn: ['http/1.1'], expected: /suite=1301 group=23 signature=0403/});
    await client({label: 'unsupported ALPN rejection', alpn: ['h2'], status: 3});
    await client({label: 'X25519 AES-128-GCM', ecdhCurve: 'X25519', expected: /suite=1301 group=29 signature=0403/});
    const rsa = {key: 'rsa-leaf.key', cert: 'rsa-chain.pem', anchor: 'rsa-root.der', sigalgs: 'rsa_pss_rsae_sha256'};
    await client({...rsa, label: 'RSA chain and RSA-PSS', expected: /suite=1301 group=23 signature=0804/});
    await client({...rsa, label: 'RSA, X25519 and AES-256-GCM', ciphers: aes256, ecdhCurve: 'X25519',
        expected: /suite=1302 group=29 signature=0804/});
    await client({...rsa, label: 'tampered AES-256-GCM record', ciphers: aes256, ecdhCurve: 'X25519',
        mode: 'damage', status: 5, expected: /suite=1302 group=29 signature=0804/});
    await client({label: 'ChaCha20-Poly1305 TLS', ciphers: 'TLS_CHACHA20_POLY1305_SHA256',
        expected: /suite=1303 group=23 signature=0403/});
    await client({label: 'tampered ChaCha20-Poly1305 record', ciphers: 'TLS_CHACHA20_POLY1305_SHA256',
        mode: 'damage', status: 5, expected: /suite=1303 group=23 signature=0403/});
    await client({label: 'hostname rejection', hostname: 'wrong.test', status: 3});
    await client({label: 'single-label wildcard SAN', hostname: 'one.wild.fixture.test',
        expected: /suite=1301 group=23 signature=0403/});
    await client({label: 'multi-label wildcard rejection', hostname: 'two.one.wild.fixture.test', status: 3});
    await client({label: 'bare wildcard suffix rejection', hostname: 'wild.fixture.test', status: 3});
    await client({label: 'unknown issuer rejection', ...rsa, anchor: root, status: 3});
    await client({label: 'invalid intermediate CA rejection', cert: 'badchain.pem', status: 3});
    await client({label: 'future-dated chain rejection', now: '946684800', status: 3});
    await client({label: 'expired chain rejection', now: '2493072000', status: 3});
    await client({label: 'unset UTC rejection', now: '0', status: 3});

    let childExit;
    const output = net.createServer(socket => { childExit = bridge(socket, ['server', leafDer, intermediateDer, keyBin]); });
    const outputPort = await listen(output);
    const peer = tls.connect({...options, host: '127.0.0.1', port: outputPort,
        ca: fs.readFileSync(root.replace(/\.der$/, '.pem')), servername: 'fixture.test', ALPNProtocols: ['h2', 'http/1.1']});
    await once(peer, 'secureConnect');
    assert.equal(peer.alpnProtocol, 'http/1.1');
    peer.write(message);
    const parts = [];
    for await (const part of peer) parts.push(part);
    const {status: serverStatus} = await childExit;
    if (serverStatus || !Buffer.concat(parts).equals(message)) throw new Error(`TLS server checks failed (${serverStatus})`);
    const unsupported = tls.connect({...options, host: '127.0.0.1', port: outputPort,
        ca: fs.readFileSync(root.replace(/\.der$/, '.pem')), servername: 'fixture.test', ALPNProtocols: ['h2']});
    await assert.rejects(once(unsupported, 'secureConnect'));
    assert.equal((await childExit).status, 3);
    output.close();
    console.log('PASS: TLS 1.3 application records in both directions against OpenSSL, ordered intermediate chain and hostname rejection.');
    clearTimeout(limit);
} catch (error) {
    console.error(error);
    process.exit(1);
}
}
