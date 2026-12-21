import { createCipheriv, createDecipheriv, randomBytes } from 'node:crypto';
import { openSync, closeSync, readSync, writeSync, fstatSync, fsyncSync,
    mkdtempSync, linkSync, rmSync, writeFileSync } from 'node:fs';
import { dirname, join, resolve } from 'node:path';

const magic = Buffer.from('OUROENC1');
const headerBytes = 28;
const tagBytes = 16;
const maxBytes = 2 ** 36 - 32;

function recoveryKey(path) {
    const input = openSync(path, 'r');
    const key = Buffer.alloc(32);
    try {
        const info = fstatSync(input);
        if (!info.isFile() || info.size !== key.length || readSync(input, key) !== key.length) {
            throw new Error('Expected a 32-byte recovery key');
        }
        return key;
    } catch (error) {
        key.fill(0);
        throw error;
    } finally {
        closeSync(input);
    }
}

function transform(operation, keyPath, source, destination) {
    const key = recoveryKey(keyPath);
    let input;
    let stage;
    try {
        input = openSync(source, 'r');
        const info = fstatSync(input, { bigint: true });
        if (!info.isFile()) throw new Error('Expected a regular backup file');
        if (info.size > BigInt(maxBytes + headerBytes + tagBytes)) throw new Error('Archive exceeds the GCM size limit');
        const header = Buffer.alloc(headerBytes);
        let bytes = Number(info.size);
        let cipher;
        if (operation === 'seal') {
            if (bytes > maxBytes) throw new Error('Archive exceeds the GCM size limit');
            magic.copy(header);
            randomBytes(12).copy(header, 8);
            header.writeBigUInt64LE(BigInt(bytes), 20);
            cipher = createCipheriv('aes-256-gcm', key, header.subarray(8, 20), { authTagLength: tagBytes });
        } else {
            bytes -= headerBytes + tagBytes;
            if (bytes < 0 || bytes > maxBytes || readSync(input, header, 0, headerBytes, 0) !== headerBytes ||
                !header.subarray(0, 8).equals(magic) || header.readBigUInt64LE(20) !== BigInt(bytes)) {
                throw new Error('Invalid encrypted archive header or length');
            }
            const tag = Buffer.alloc(tagBytes);
            if (readSync(input, tag, 0, tagBytes, headerBytes + bytes) !== tagBytes) throw new Error('Missing tag');
            cipher = createDecipheriv('aes-256-gcm', key, header.subarray(8, 20), { authTagLength: tagBytes });
            cipher.setAuthTag(tag);
        }
        cipher.setAAD(header);
        stage = mkdtempSync(join(dirname(resolve(destination)), '.ouros-archive-'));
        const staged = join(stage, 'payload');
        const output = openSync(staged, 'wx', 0o600);
        try {
            const write = data => {
                let offset = 0;
                while (offset < data.length) offset += writeSync(output, data, offset, data.length - offset);
            };
            if (operation === 'seal') write(header);
            const buffer = Buffer.alloc(1024 * 1024);
            for (let offset = 0; offset < bytes;) {
                const count = readSync(input, buffer, 0, Math.min(buffer.length, bytes - offset),
                    offset + (operation === 'open' ? headerBytes : 0));
                if (!count) throw new Error('Archive changed during processing');
                write(cipher.update(buffer.subarray(0, count)));
                offset += count;
            }
            write(cipher.final());
            if (operation === 'seal') write(cipher.getAuthTag());
            const after = fstatSync(input, { bigint: true });
            if (after.size !== info.size || after.mtimeNs !== info.mtimeNs || after.ctimeNs !== info.ctimeNs) {
                throw new Error('Archive changed during processing');
            }
            fsyncSync(output);
        } finally {
            closeSync(output);
        }
        linkSync(staged, destination);
    } finally {
        key.fill(0);
        if (input !== undefined) closeSync(input);
        if (stage) rmSync(stage, { recursive: true, force: true });
    }
}

try {
    const [operation, key, source, destination, ...extra] = process.argv.slice(2);
    if (operation === 'keygen' && key && !source) {
        const material = randomBytes(32);
        try { writeFileSync(key, material, { flag: 'wx', mode: 0o600 }); }
        finally { material.fill(0); }
    } else if (['seal', 'open'].includes(operation) && key && source && destination && !extra.length) {
        transform(operation, key, source, destination);
    } else {
        throw new Error('Usage: backup-crypto.mjs keygen KEY | seal|open KEY SOURCE DESTINATION');
    }
} catch (error) {
    console.error('backup-crypto: ' + error.message);
    process.exitCode = 1;
}
