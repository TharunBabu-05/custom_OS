import fs from 'node:fs';
import net from 'node:net';
import tls from 'node:tls';
import {spawn} from 'node:child_process';
import {once} from 'node:events';

const [app, root, leaf, chain, leafDer, intermediateDer, keyBin] = process.argv.slice(2);
const message = Buffer.from('interop TLS check\0');
const options = {minVersion: 'TLSv1.3', maxVersion: 'TLSv1.3',
    ciphers: 'TLS_AES_128_GCM_SHA256', ecdhCurve: 'prime256v1'};

async function listen(server) {
    server.listen(0, '127.0.0.1');
    await once(server, 'listening');
    return server.address().port;
}
function bridge(socket, args) {
    const child = spawn(app, args, {windowsHide: true, stdio: ['pipe', 'pipe', 'inherit']});
    child.stdin.on('error', () => socket.destroy());
    socket.on('error', () => child.kill());
    socket.pipe(child.stdin);
    child.stdout.pipe(socket);
    return once(child, 'exit');
}

const limit = setTimeout(() => {
    console.error('TLS interop timed out');
    process.exit(1);
}, 20000);
try {
    const input = tls.createServer({...options, key: fs.readFileSync(leaf), cert: fs.readFileSync(chain)},
        socket => {
            socket.on('error', () => socket.destroy());
            socket.pipe(socket);
        });
    const port = await listen(input);
    const [clientStatus] = await bridge(net.connect(port, '127.0.0.1'), ['client', root, 'fixture.test']);
    const [badName] = await bridge(net.connect(port, '127.0.0.1'), ['client', root, 'wrong.test']);
    input.close();
    if (clientStatus || badName !== 3) throw new Error(`TLS client checks failed (${clientStatus}, ${badName})`);

    let childExit;
    const output = net.createServer(socket => { childExit = bridge(socket, ['server', leafDer, intermediateDer, keyBin]); });
    const outputPort = await listen(output);
    const peer = tls.connect({...options, host: '127.0.0.1', port: outputPort,
        ca: fs.readFileSync(root.replace(/\.der$/, '.pem')), servername: 'fixture.test'});
    await once(peer, 'secureConnect');
    peer.write(message);
    const parts = [];
    for await (const part of peer) parts.push(part);
    const [serverStatus] = await childExit;
    output.close();
    if (serverStatus || !Buffer.concat(parts).equals(message)) throw new Error(`TLS server checks failed (${serverStatus})`);
    console.log('PASS: TLS 1.3 application records in both directions against OpenSSL, ordered intermediate chain and hostname rejection.');
    clearTimeout(limit);
} catch (error) {
    console.error(error);
    process.exit(1);
}
