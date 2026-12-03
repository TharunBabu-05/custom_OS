import { createCipheriv, createHmac, hkdfSync, pbkdf2Sync, randomBytes } from "node:crypto";
import { closeSync, fstatSync, fsyncSync, openSync, readSync, unlinkSync, writeSync } from "node:fs";
import { resolve } from "node:path";
import { pathToFileURL } from "node:url";

const sectorBytes = 512;

function readExact(fd, buffer, offset) {
    if (readSync(fd, buffer, 0, buffer.length, offset) !== buffer.length) {
        throw new Error("Short image read");
    }
}

function writeExact(fd, buffer, offset) {
    if (writeSync(fd, buffer, 0, buffer.length, offset) !== buffer.length) {
        throw new Error("Short image write");
    }
}

function partition(mbr, capacity) {
    if (mbr.readUInt16LE(510) !== 0xaa55) throw new Error("Invalid MBR signature");
    const entries = [];
    for (let index = 0; index < 4; index++) {
        const offset = 446 + 16 * index;
        const type = mbr[offset + 4];
        const start = mbr.readUInt32LE(offset + 8);
        const sectors = mbr.readUInt32LE(offset + 12);
        if (!type && !start && !sectors) continue;
        if (!type || start < 2048 || !sectors || start + sectors > capacity ||
            start + sectors > 0xffffffff ||
            entries.some(p => start < p.start + p.sectors && p.start < start + sectors)) {
            throw new Error("Invalid MBR partition bounds");
        }
        entries.push({ type, start, sectors });
    }
    const data = entries.filter(entry => entry.type === 0xda);
    if (data.length !== 1 || data[0].sectors < 2048) throw new Error("Expected one OurOS data partition");
    return data[0];
}

export function sealImage(source, destination, password) {
    if (![source, destination].every(path => /\.img$/i.test(path))) throw new Error("Use regular .img files");
    if (password.length < 8 || password.length > 96 || password.some(byte => byte < 32 || byte > 126)) {
        throw new Error("Use 8–96 printable ASCII password characters");
    }
    const input = openSync(source, "r");
    let output, complete = false;
    try {
        const stat = fstatSync(input), size = stat.size;
        if (!stat.isFile() || size % sectorBytes) throw new Error("Expected a sector-aligned disk image");
        const sector = Buffer.alloc(sectorBytes), header = Buffer.alloc(sectorBytes);
        readExact(input, sector, 0);
        const data = partition(sector, size / sectorBytes);
        readExact(input, header, sectorBytes);
        if (header.some(byte => byte !== 0)) throw new Error("Image header sector is already in use");
        readExact(input, sector, data.start * sectorBytes);
        if (!["OUROSDAT", "OUROSE06"].includes(sector.toString("ascii", 0, 8))) {
            throw new Error("The source needs a plaintext OurOS data volume");
        }
        header.write("OURCRYP1");
        const salt = randomBytes(16);
        salt.copy(header, 8);
        header.writeUInt32LE(data.start, 24);
        header.writeUInt32LE(data.sectors, 28);
        const stretched = pbkdf2Sync(password, salt, 120000, 32, "sha256");
        const key = Buffer.from(hkdfSync("sha256", stretched, salt, "OurFS-Crypt XTS plus header verification", 96));
        stretched.fill(0);
        try {
            const tag = createHmac("sha256", key.subarray(64)).update(header.subarray(0, 32)).digest();
            tag.copy(header, 32);tag.fill(0);
            output = openSync(destination, "wx", 0o600);
            const chunk = Buffer.alloc(1024 * 1024), tweak = Buffer.alloc(16);
            for (let offset = 0; offset < size; offset += chunk.length) {
                const bytes = chunk.subarray(0, Math.min(chunk.length, size - offset));
                readExact(input, bytes, offset);
                const start = Math.max(offset / sectorBytes, data.start);
                const end = Math.min((offset + bytes.length) / sectorBytes, data.start + data.sectors);
                for (let lba = start; lba < end; lba++) {
                    const index = lba * sectorBytes - offset;
                    tweak.writeUInt32LE(lba - data.start);
                    const cipher = createCipheriv("aes-256-xts", key.subarray(0, 64), tweak);
                    cipher.setAutoPadding(false);
                    const encrypted = cipher.update(bytes.subarray(index, index + sectorBytes));
                    if (encrypted.length !== sectorBytes || cipher.final().length) {
                        throw new Error("Unexpected XTS output size");
                    }
                    encrypted.copy(bytes, index);
                }
                writeExact(output, bytes, offset);
            }
            chunk.fill(0);
            writeExact(output, header, sectorBytes);
            fsyncSync(output);
            complete = true;
        } finally {
            key.fill(0);
        }
    } finally {
        closeSync(input);
        if (output !== undefined) {
            closeSync(output);
            if (!complete) unlinkSync(destination);
        }
    }
}

async function secret(prompt) {
    const input = process.stdin;
    if (!input.isTTY) throw new Error("Use an interactive terminal for the password");
    const buffer = Buffer.alloc(96);
    let size = 0, valid = true;
    process.stdout.write(prompt);
    input.setRawMode(true);
    try {
        return await new Promise((done, reject) => {
            const receive = chunk => {
                for (const byte of chunk) {
                    if (byte === 3 || byte === 13 || byte === 10) {
                        input.off("data", receive);
                        if (!valid || byte === 3) {
                            buffer.fill(0);reject(new Error("Password input cancelled or invalid"));
                        } else done(buffer.subarray(0, size));
                        return;
                    }
                    if (byte === 8 || byte === 127) {
                        if (size) buffer[--size] = 0;
                    } else if (byte >= 32 && byte <= 126 && size < buffer.length) {
                        buffer[size++] = byte;
                    } else valid = false;
                }
            };
            input.on("data", receive);
            input.resume();
        });
    } finally {
        input.setRawMode(false);
        input.pause();
        process.stdout.write("\n");
    }
}

if (process.argv[1] && import.meta.url === pathToFileURL(resolve(process.argv[1])).href) {
    let first, second;
    try {
        if (process.argv.length !== 4) throw new Error("Usage: node scripts/crypt-image.mjs SOURCE.img NEW.img");
        first = await secret("New OurFS-Crypt password: ");
        second = await secret("Repeat password: ");
        if (!first.equals(second)) throw new Error("Passwords differ");
        sealImage(process.argv[2], process.argv[3], first);
        console.log("Created encrypted image copy.");
    } catch (error) {
        console.error(error.message);
        process.exitCode = 1;
    } finally {
        first?.fill(0);
        second?.fill(0);
    }
}
