import dgram from 'node:dgram';
import net from 'node:net';
import http from 'node:http';
import https from 'node:https';
import { generateKeyPairSync } from 'node:crypto';
import { mkdirSync, readFileSync, writeFileSync } from 'node:fs';
import { join } from 'node:path';

function sshFixture(directory) {
    mkdirSync(directory, { recursive: true });
    function keyPair() {
        const key = generateKeyPairSync('ec', { namedCurve: 'prime256v1' }).privateKey;
        const jwk = key.export({ format: 'jwk' });
        return {
            public: Buffer.concat([Buffer.from(jwk.x, 'base64url'), Buffer.from(jwk.y, 'base64url')]),
            secret: Buffer.from(jwk.d, 'base64url'),
            pem: key.export({ type: 'sec1', format: 'pem' })
        };
    }
    function field(value) {
        const data = Buffer.from(value);
        const length = Buffer.alloc(4);
        length.writeUInt32BE(data.length);
        return Buffer.concat([length, data]);
    }
    const host = keyPair();
    const client = keyPair();
    const algorithm = 'ecdsa-sha2-nistp256';
    const blob = Buffer.concat([field(algorithm), field('nistp256'),
        field(Buffer.concat([Buffer.from([4]), host.public]))]);
    const files = {
        'host.pub': `${algorithm} ${blob.toString('base64')}\n`,
        'user.pem': client.pem,
        'QTESTSHK.BIN': host.secret,
        'QTESTSHA.BIN': client.public,
        'QTESTSHP.BIN': host.public,
        'QTESTSCK.BIN': client.secret
    };
    for (const [name, bytes] of Object.entries(files)) {
        writeFileSync(join(directory, name), bytes, { flag: 'wx', mode: 0o600 });
    }
}

async function checkDashboard(port) {
    const url = `127.0.0.1:${port}`;
    const page = await fetch(`http://${url}/`, { signal: AbortSignal.timeout(5000) });
    if (!page.ok || !(await page.text()).includes('OurOS system monitor')) throw Error('Dashboard HTML missing');
    const snapshots = [];
    const socket = new WebSocket(`ws://${url}/stats`);
    try {
        await new Promise((resolve, reject) => {
            const timeout = setTimeout(() => reject(Error('Dashboard WebSocket timed out')), 7000);
            socket.onerror = () => { clearTimeout(timeout); reject(Error('Dashboard WebSocket failed')); };
            socket.onmessage = event => {
                try {
                    const data = JSON.parse(event.data);
                    if (data.online_cpus < 1 || data.total_kib < data.free_kib ||
                        !Number.isInteger(data.tcp_rx) || !Number.isInteger(data.udp_rx)) throw Error('Invalid snapshot');
                    snapshots.push(data);
                    if (snapshots.length !== 2) return;
                    if (snapshots[1].uptime_ms <= snapshots[0].uptime_ms) throw Error('Stale dashboard');
                    clearTimeout(timeout); resolve();
                } catch (error) { clearTimeout(timeout); reject(error); }
            };
        });
    } finally { socket.close(); }
}

function udp(family, address, port, reply) {
    const socket = dgram.createSocket(family);
    socket.on('message', (message, peer) => {
        const answer = reply(message);
        if (answer) socket.send(answer, peer.port, peer.address);
    });
    return new Promise((resolve, reject) => {
        socket.once('error', reject);
        socket.bind(port, address, () => resolve(socket.address().port));
    });
}

function listen(server, address) {
    return new Promise((resolve, reject) => {
        server.once('error', reject);
        server.listen(0, address, () => resolve(server.address().port));
    });
}

function dns(query) {
    const question = Buffer.from('076669787475726504746573740000010001', 'hex');
    if (query.length !== 12 + question.length || !query.subarray(12).equals(question)) return;
    const result = Buffer.concat([query, Buffer.from('c00c000100010000003c0004c0000209', 'hex')]);
    result.writeUInt16BE(0x8180, 2);
    result.writeUInt16BE(1, 6);
    return result;
}

function time(query) {
    if (query.length !== 48 || query[0] !== 0x23) return;
    const response = Buffer.alloc(48);
    response[0] = 0x24;
    response[1] = 2;
    const seconds = (Math.floor(Date.now() / 1000) + 2208988800) >>> 0;
    query.copy(response, 24, 40);
    response.writeUInt32BE(seconds, 32);
    response.writeUInt32BE(seconds, 40);
    return response;
}

function echoFile(socket) {
    let bytes = 0;
    socket.on('error', () => socket.destroy());
    socket.on('data', data => {
        bytes += data.length;
        if (bytes >= 16384) socket.end(data);
        else socket.write(data);
    });
}

async function impairTcp(port) {
    let input;
    let pending = Buffer.alloc(0);
    let dropped = false;
    let dataPackets = 0;
    const replay = net.createServer(socket => { input = socket; socket.on('error', () => {}); });
    const capture = net.createServer(socket => {
        socket.on('error', () => {});
        socket.on('data', chunk => {
            pending = Buffer.concat([pending, chunk]);
            while (pending.length >= 4) {
                const size = pending.readUInt32BE();
                if (size < 14 || size > 65536) { socket.destroy(); return; }
                if (pending.length < size + 4) break;
                const packet = pending.subarray(0, size + 4);
                pending = pending.subarray(size + 4);
                const frame = packet.subarray(4);
                const ipHeader = (frame[14] & 15) * 4;
                const tcp = 14 + ipHeader;
                const match = size >= tcp + 20 && frame.readUInt16BE(12) === 0x0800 && frame[23] === 6 &&
                    frame.readUInt16BE(tcp + 2) === port && frame.readUInt16BE(16) > ipHeader + (frame[tcp + 12] >> 4) * 4;
                if (match) {
                    ++dataPackets;
                    if (!dropped) {
                        dropped = true;
                        process.stdout.write('TCP impairment dropped first payload frame\n');
                        continue;
                    }
                    if (dataPackets % 5 === 0) {
                        setTimeout(() => { if (input?.writable) input.write(packet); }, 60);
                        continue;
                    }
                }
                if (input?.writable) input.write(packet);
            }
        });
    });
    return { replay: await listen(replay, '127.0.0.1'), capture: await listen(capture, '127.0.0.1') };
}

try {
    if (process.argv[2] === '--ssh-fixture' && process.argv.length === 4) {
        sshFixture(process.argv[3]);
        process.exit(0);
    }
    if (process.argv[2] === '--websocket') {
        await checkDashboard(Number(process.argv[3]));
        console.log('PASS: QEMU dashboard returned HTML and two live WebSocket snapshots.');
        process.exit(0);
    }
    const dns4 = await udp('udp4', '127.0.0.1', 0, dns);
    const sntp = await udp('udp4', '127.0.0.1', 0, time);
    const udp4 = await udp('udp4', '127.0.0.1', 0, message => message);
    const udp6 = await udp('udp6', '::1', 0, message => message);
    const tcp4 = await listen(net.createServer(echoFile), '127.0.0.1');
    const tcp6 = await listen(net.createServer(echoFile), '::1');
    let previous;
    let served = 0;
    const http4 = await listen(http.createServer((request, response) => {
        if (request.url !== '/check' || (served && previous !== request.socket)) {
            response.writeHead(400).end();
            return;
        }
        previous = request.socket;
        served++;
        response.write('http-');
        response.end('fixture-ok\n');
    }), '127.0.0.1');
    let doh4;
    const tlsIndex = process.argv.indexOf('--tls');
    if (tlsIndex !== -1) {
        const directory = process.argv[tlsIndex + 1];
        const options = { key: readFileSync(join(directory, 'leaf.key')),
            cert: readFileSync(join(directory, 'chain.pem')), minVersion: 'TLSv1.3' };
        doh4 = await listen(https.createServer(options, async (request, response) => {
            if (request.method !== 'POST' || request.url !== '/dns-query' ||
                request.headers['content-type'] !== 'application/dns-message' ||
                request.headers.accept !== 'application/dns-message') {
                response.writeHead(400).end();
                return;
            }
            const chunks = [];
            for await (const chunk of request) chunks.push(chunk);
            const query = Buffer.concat(chunks);
            const reply = dns(query);
            if (!reply || query.readUInt16BE(0) !== 0) { response.writeHead(400).end(); return; }
            response.writeHead(200, { 'Content-Type': 'application/dns-message', 'Content-Length': reply.length, Age: '7' });
            response.end(reply);
        }), '127.0.0.1');
    }
    const impairment = process.argv.includes('--impair') ? await impairTcp(tcp4) : {};
    process.stdout.write(JSON.stringify({dns4, sntp, udp4, udp6, tcp4, tcp6, http4, doh4, ...impairment}) + '\n');
} catch (error) {
    process.stderr.write(error.message + '\n');
    process.exit(1);
}
