import dgram from 'node:dgram';
import net from 'node:net';
import http from 'node:http';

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

try {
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
    process.stdout.write(JSON.stringify({dns4, sntp, udp4, udp6, tcp4, tcp6, http4}) + '\n');
} catch (error) {
    process.stderr.write(error.message + '\n');
    process.exit(1);
}
