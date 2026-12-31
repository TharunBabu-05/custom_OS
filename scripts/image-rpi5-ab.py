"""Create and verify a Pi 5 dual-slot image from a verified two-partition image."""
import argparse
import hashlib
import json
import os
import runpy
import shutil
import struct
import subprocess
import tempfile
from pathlib import Path
from urllib.parse import urlsplit
from urllib.request import HTTPRedirectHandler, build_opener

SECTOR = 512
END = 0x0FFFFFFF
AUTOBOOT = b"[all]\ntryboot_a_b=1\nboot_partition=1\n[tryboot]\nboot_partition=4\n"
STAGE_BYTES = 128 * 1024 * 1024
SENTINEL = b"ouros-release-acceptance-sentinel\n"
BOOT_LAYOUT = ((11, 12), (0xda,), (11, 12), (11, 12))
REPOSITORY = Path(__file__).with_name("build-repository.py")


def read(file, lba, sectors=1):
    file.seek(lba * SECTOR)
    data = file.read(sectors * SECTOR)
    if len(data) != sectors * SECTOR:
        raise ValueError("truncated disk image")
    return bytearray(data)


def write(file, lba, data):
    file.seek(lba * SECTOR)
    file.write(data)


def u32(data, offset):
    return struct.unpack_from("<I", data, offset)[0]


class Fat:
    def __init__(self, file, start, length):
        self.file, self.start = file, start
        self.bpb = read(file, start)
        self.reserved = struct.unpack_from("<H", self.bpb, 14)[0]
        self.fatsize = u32(self.bpb, 36)
        if (self.bpb[11:14] != b"\x00\x02\x01" or self.bpb[16] != 2 or
                self.reserved < 9 or not self.fatsize or u32(self.bpb, 44) != 2 or
                length != u32(self.bpb, 32) or self.bpb[-2:] != b"\x55\xaa"):
            raise ValueError("unsupported boot volume geometry")
        self.first = start + self.reserved + self.fatsize * 2
        self.limit = start + length - self.first + 2
        if not 65527 <= self.limit <= self.fatsize * SECTOR // 4:
            raise ValueError("invalid FAT32 cluster count")

    def cluster(self, number):
        if not 2 <= number < self.limit:
            raise ValueError("invalid FAT cluster")
        return self.first + number - 2

    def table(self, number, value=None):
        sector, offset = divmod(number * 4, SECTOR)
        primary = self.start + self.reserved + sector
        data = read(self.file, primary)
        if value is None:
            return u32(data, offset) & END
        struct.pack_into("<I", data, offset, value)
        for lba in (primary, primary + self.fatsize):
            write(self.file, lba, data)

    def chain(self, number):
        seen = set()
        while number < 0x0FFFFFF8:
            if number in seen:
                raise ValueError("FAT chain loop")
            seen.add(number)
            yield self.cluster(number)
            number = self.table(number)

    def identify(self, label):
        struct.pack_into("<I", self.bpb, 28, self.start)
        self.bpb[71:82] = label
        write(self.file, self.start, self.bpb)
        write(self.file, self.start + 6, self.bpb)
        root = read(self.file, self.first)
        if root[11] not in (0, 8):
            raise ValueError("unexpected root volume-label position")
        root[:12] = label + b"\x08"
        write(self.file, self.first, root)

    def find(self, name):
        for lba in self.chain(2):
            data = read(self.file, lba)
            for offset in range(0, SECTOR, 32):
                row = data[offset:offset+32]
                if not row[0]:
                    return None
                if row[:11] == name and row[11] == 32:
                    return ((struct.unpack_from("<H", row, 20)[0] << 16) |
                            struct.unpack_from("<H", row, 26)[0], u32(row, 28))
        return None

    def contents(self, name, limit=None):
        info = self.find(name)
        if info is None:
            raise ValueError(f"missing {name!r}")
        cluster, size = info
        if limit is not None and size > limit:
            raise ValueError(f"oversized FAT file {name!r}")
        data = bytearray()
        for lba in self.chain(cluster):
            if len(data) >= size:
                raise ValueError(f"bad FAT chain size for {name!r}")
            data.extend(read(self.file, lba))
        if len(data) < size:
            raise ValueError(f"bad FAT chain size for {name!r}")
        return bytes(data[:size])

    def recovery(self):
        info = self.find(b"CMDLINE TXT")
        if info is None or info[1] > SECTOR:
            raise ValueError("expected a one-sector CMDLINE.TXT")
        cluster, size = info
        data = self.contents(b"CMDLINE TXT")
        original = b"ouros.startup=shell"
        recovery = b"ouros.startup=resc "
        if data.split().count(original) != 1 or len(original) != len(recovery):
            raise ValueError("expected exactly one shell startup argument")
        tokens = data.split()
        if any(t.startswith(b"ouros.startup=") and t != original for t in tokens):
            raise ValueError("duplicate startup argument")
        write(self.file,self.cluster(cluster),data.replace(original,recovery).ljust(SECTOR,b"\0"))

    def add_file(self, name, contents):
        if len(name) != 11 or not contents or self.find(name):
            raise ValueError(f"invalid or existing FAT file {name!r}")
        info = read(self.file, self.start + 1)
        free, cluster = u32(info, 488), u32(info, 492)
        count = (len(contents) + SECTOR - 1) // SECTOR
        if not 2 <= cluster < self.limit or not count <= free < self.limit or cluster + count > self.limit:
            raise ValueError("invalid free cluster hint")
        if any(self.table(n) for n in range(cluster, cluster+count)):
            raise ValueError("expected sequential free clusters")
        for lba in self.chain(2):
            block = read(self.file, lba)
            for pos in range(0, SECTOR, 32):
                if not block[pos]:
                    break
            else:
                continue
            break
        else:
            if count+1 > free or cluster+count+1 > self.limit or self.table(cluster+count):
                raise ValueError("no room to grow FAT root directory")
            tail = lba-self.first+2
            block = bytearray(SECTOR)
            lba = self.cluster(cluster)
            write(self.file, lba, block)
            self.table(cluster, END)
            self.table(tail, cluster)
            cluster += 1
            free -= 1
            pos = 0
        struct.pack_into("<11sB8xH4xHI", block, pos, name, 32,
                         cluster >> 16, cluster & 0xffff, len(contents))
        for n in range(cluster, cluster+count):
            self.table(n, END if n+1 == cluster+count else n+1)
        write(self.file, self.cluster(cluster), contents.ljust(count*SECTOR,b"\0"))
        write(self.file, lba, block)
        struct.pack_into("<II", info, 488, free-count, cluster+count)
        for offset in (1, 7):
            write(self.file, self.start+offset, info)


def partition(table, slot):
    entry = 446 + slot * 16
    return table[entry+4], u32(table, entry+8), u32(table, entry+12)


def add_partition(mbr, slot, start, length):
    struct.pack_into("<8sII", mbr, 446+slot*16,
                     b"\x00\xfe\xff\xff\x0c\xfe\xff\xff", start, length)


def factory_state(kernel):
    state = bytearray(SECTOR)
    struct.pack_into("<8s10I", state, 0, b"OUROSBT1", 1, 0, 1, 1, 0, 0, 0, 1, 0, 0)
    state[48:80] = hashlib.sha256(kernel).digest()
    state[480:] = hashlib.sha256(state[:480]).digest()
    return state


def acceptance_fixtures(shared, kernel, config, work):
    repository = runpy.run_path(str(REPOSITORY))
    openssl = repository["default_openssl"]()
    key = work / "test-key.pem"
    subprocess.run([openssl, "genpkey", "-algorithm", "EC", "-pkeyopt", "ec_paramgen_curve:prime256v1",
                    "-out", str(key)], check=True, capture_output=True)
    kernel_file = work / "OUROS.IMG"
    kernel_file.write_bytes(kernel)
    config_file = work / "CONFIG.TXT"
    files = {}
    for sequence in (2, 3):
        config_file.write_bytes(acceptance_config(config, sequence))
        release, pin = repository["build_release"](
            [f"OUROS.IMG={kernel_file}", f"CONFIG.TXT={config_file}"], sequence, "aarch64", key, openssl)
        files[f"REL{sequence}    ORB".encode("ascii")] = release
    files[b"TRUST   TXT"] = (pin + "\n").encode("ascii")
    state = factory_state(kernel)
    files[b"SLOTSTATBIN"] = state
    for name, contents in files.items():
        shared.add_file(name, contents)
        if shared.contents(name) != contents:
            raise ValueError(f"exchange file readback failed for {name!r}")
    for offset in (2, 3):
        write(shared.file, shared.start+offset, state)
        if read(shared.file, shared.start+offset) != state:
            raise ValueError("installer state readback failed")
    print(f"SHA256 (OUROS.IMG in A and B): {state[48:80].hex()}")
    print(f"Acceptance signer fingerprint: {pin}")


def generate(source, target, acceptance=False):
    with source.open("rb") as src, target.open("w+b") as out:
        mbr = read(src, 0)
        kind, a_start, length = partition(mbr, 0)
        data_kind, data_start, data_length = partition(mbr, 1)
        if (mbr[-2:] != b"\x55\xaa" or kind not in (11, 12) or data_kind != 0xda or
                not a_start or not data_length or a_start + length > data_start or
                len(read(src, data_start+data_length-1)) != SECTOR or
                any(mbr[478:510])):
            raise ValueError("expected a two-partition OurOS image")
        exchange = (max(data_start+data_length, source.stat().st_size//SECTOR)+2047)//2048*2048
        b_start = exchange + length
        src.seek(0)
        shutil.copyfileobj(src, out, 1024*1024)
        out.truncate((b_start+length)*SECTOR)
        # Copy the unmodified boot slot before adding A's firmware selector.
        for offset in range(0,length,2048):
            write(out,b_start+offset,read(src,a_start+offset,min(2048,length-offset)))
        a = Fat(out,a_start,length)
        b = Fat(out,b_start,length)
        a.identify(b"OUROSA     ")
        b.identify(b"OUROSB     ")
        b.recovery()
        a.add_file(b"AUTOBOOTTXT", AUTOBOOT)
        for offset in (0,1,2,6,7,8):
            write(out,exchange+offset,read(out,a_start+offset))
        shared = Fat(out,exchange,length)
        shared.identify(b"OUROSEXCHNG")
        for cluster, value in enumerate((0x0FFFFFF8,END,END)):
            shared.table(cluster,value)
        info = read(out,exchange+1)
        struct.pack_into("<II", info, 488, shared.limit-3, 3)
        for offset in (1,7):
            write(out,exchange+offset,info)
        add_partition(mbr,2,exchange,length)
        add_partition(mbr,3,b_start,length)
        write(out,0,mbr)
        if acceptance:
            if read(out,data_start)[:8] != b"OUROSFV7":
                raise ValueError("expected v7 /data on acceptance media")
            acceptance_fixtures(shared, a.contents(b"OUROS   IMG"), a.contents(b"CONFIG  TXT"), target.parent)
        if (a.contents(b"AUTOBOOTTXT") != AUTOBOOT or b.find(b"AUTOBOOTTXT") is not None or
                a.contents(b"OUROS   IMG") != b.contents(b"OUROS   IMG") or
                a.contents(b"CONFIG  TXT") != b.contents(b"CONFIG  TXT") or
                b"ouros.startup=resc" not in b.contents(b"CMDLINE TXT").split() or
                shared.find(b"OUROS   IMG") is not None or any(
                    read(out,data_start+offset,min(2048,data_length-offset)) !=
                    read(src,data_start+offset,min(2048,data_length-offset))
                    for offset in range(0,data_length,2048))):
            raise ValueError("image contents failed verification")
        for vol,label in ((a,b"OUROSA     "),(b,b"OUROSB     "),(shared,b"OUROSEXCHNG")):
            if any(read(out,vol.start+i)[71:82] != label for i in (0,6)):
                raise ValueError("volume label mismatch")
        exchange_status = "initialized installer state and signed fixtures" if acceptance else "empty exchange"
        print(f"PASS: both FAT boot slots, tryboot selector, {exchange_status} and preserved /data")


def digest(stream):
    return hashlib.file_digest(stream, "sha256").hexdigest()


def image_partitions(file, required):
    mbr = read(file, 0)
    if mbr[-2:] != b"\x55\xaa" or file.seek(0, 2) % SECTOR:
        raise ValueError("expected a sector-aligned MBR image")
    end = file.tell() // SECTOR
    rows = [partition(mbr, i) for i in range(4)]
    for (kind, start, length), types in zip(rows, required):
        if kind not in types or (kind and (not start or not length or start + length > end)):
            raise ValueError("partition type or bounds do not match the update layout")
        if not kind and (start or length):
            raise ValueError("unexpected unused partition data")
    spans = sorted((start, start + length) for kind, start, length in rows if kind)
    if any(left[1] > right[0] for left, right in zip(spans, spans[1:])):
        raise ValueError("overlapping image partitions")
    return rows


def copy_slot(src, dst, source_start, target_start, length):
    for offset in range(0, length, 2048):
        write(dst, target_start + offset, read(src, source_start + offset, min(length - offset, 2048)))


def stage_b(current, candidate, destination):
    """Create a copy with a new B slot. Firmware still defaults to slot A."""
    with current.open("rb") as base, candidate.open("rb") as source:
        a, _, exchange, b = image_partitions(base, ((11, 12), (0xda,), (11, 12), (11, 12)))
        slot, *_ = image_partitions(source, ((11, 12), (0xda,), (0,), (0,)))
        if b[2] != slot[2] or base.tell() != (b[1]+b[2])*SECTOR:
            raise ValueError("inactive slot size or placement differs")
        for row, label in ((a,b"OUROSA     "), (b,b"OUROSB     "), (exchange,b"OUROSEXCHNG")):
            volume = Fat(base,*row[1:])
            if volume.bpb[71:82] != label:
                raise ValueError("target volume label mismatch")
        if Fat(base,*a[1:]).contents(b"AUTOBOOTTXT") != AUTOBOOT:
            raise ValueError("expected A to be the default boot slot")
        candidate_boot = Fat(source,*slot[1:])
        kernel = candidate_boot.contents(b"OUROS   IMG")
        if (len(kernel)<64 or kernel[56:60]!=b"ARM\x64" or candidate_boot.find(b"AUTOBOOTTXT") or
                b"kernel=ouros.img" not in candidate_boot.contents(b"CONFIG  TXT").lower().splitlines()):
            raise ValueError("candidate does not contain a standalone OurOS AArch64 boot slot")
        base.seek(0)
        with destination.open("x+b") as out:
            shutil.copyfileobj(base,out,1024*1024)
            copy_slot(source,out,slot[1],b[1],b[2])
            replacement = Fat(out,*b[1:])
            replacement.identify(b"OUROSB     ")
            out.flush()
            os.fsync(out.fileno())
            for offset in range(0,b[2],2048):
                count=min(b[2]-offset,2048)
                expected=read(source,slot[1]+offset,count)
                for sector in (0,6):
                    if offset<=sector<offset+count:
                        at=(sector-offset)*SECTOR
                        struct.pack_into("<I",expected,at+28,b[1])
                        expected[at+71:at+82]=b"OUROSB     "
                root=candidate_boot.first-slot[1]
                if offset<=root<offset+count:
                    at=(root-offset)*SECTOR
                    expected[at:at+12]=b"OUROSB     \x08"
                if read(out,b[1]+offset,count)!=expected:
                    raise ValueError("slot B readback failed")
            for start in range(0,b[1],2048):
                count=min(2048,b[1]-start)
                if read(out,start,count) != read(base,start,count):
                    raise ValueError("staging changed bytes outside slot B")


def verify_candidate(candidate, manifest, signature, key, openssl):
    if manifest.stat().st_size > 4096 or signature.stat().st_size > 256:
        raise ValueError("signed release metadata exceeds limits")
    subprocess.run([openssl,"dgst","-sha256","-verify",str(key),"-signature",str(signature),str(manifest)],
                   check=True)
    with candidate.open("rb") as data:
        expected = {"format":"ouros-pi5-stage-b","bytes":STAGE_BYTES,"sha256":digest(data)}
    if candidate.stat().st_size != STAGE_BYTES or json.loads(manifest.read_bytes()) != expected:
        raise ValueError("candidate length, type or SHA-256 differs from the signed manifest")


def acceptance_config(config, sequence):
    return config.rstrip(b"\r\n") + f"\n# Acceptance release {sequence}\n".encode("ascii")


def verify_fixture(bundle, sequence, kernel, config, pin, work, repository):
    header = struct.pack("<8sIBB2x", b"OUROSOS1", sequence, 1, 2)
    public_key = bundle[16:80]
    if bundle[:16] != header or len(public_key) != 64 or hashlib.sha256(public_key).hexdigest().encode() != pin:
        raise ValueError(f"REL{sequence}.ORB architecture, sequence, or TRUST.TXT fingerprint mismatch")
    payload = bytearray(header + public_key)
    for name, data in ((b"OUROS.IMG", kernel), (b"CONFIG.TXT", acceptance_config(config, sequence))):
        payload.extend(struct.pack("<24sI", name, len(data)) + hashlib.sha256(data).digest() + data)
    if len(bundle) != len(payload) + 64 or bundle[:-64] != payload:
        raise ValueError(f"REL{sequence}.ORB signed files differ from the expected kernel or config")

    # Convert the on-disk r||s signature to DER for OpenSSL verification.
    scalars = []
    for scalar in (bundle[-64:-32], bundle[-32:]):
        value = scalar.lstrip(b"\0") or b"\0"
        if value[0] & 0x80:
            value = b"\0" + value
        scalars.append(bytes((2, len(value))) + value)
    encoded = b"".join(scalars)
    signature = work / "release.der"
    key = work / "key.der"
    signature.write_bytes(bytes((0x30, len(encoded))) + encoded)
    key.write_bytes(repository["P256_SPKI"] + public_key)
    result = subprocess.run([repository["default_openssl"](), "dgst", "-sha256", "-keyform", "DER",
                             "-verify", str(key), "-signature", str(signature)],
                            input=payload, capture_output=True)
    if result.returncode:
        raise ValueError(f"REL{sequence}.ORB signature verification failed")


def verify_acceptance(image):
    """Validate a factory acceptance image before it is copied to physical media."""
    repository = runpy.run_path(str(REPOSITORY))
    release_limit = repository["RELEASE_MAX_BYTES"]
    with image.open("rb") as source:
        a, data, exchange, b = image_partitions(source, BOOT_LAYOUT)
        end = source.tell() // SECTOR
        if not (a[2] == exchange[2] == b[2] and a[1] >= 2048 and
                a[1]+a[2] <= data[1] and data[1]+data[2] <= exchange[1] and
                exchange[1]+exchange[2] == b[1] and b[1]+b[2] == end):
            raise ValueError("incompatible acceptance partition order or size")
        slot_a, shared, slot_b = (Fat(source, *row[1:]) for row in (a, exchange, b))
        for vol, label in ((slot_a,b"OUROSA     "), (shared,b"OUROSEXCHNG"), (slot_b,b"OUROSB     ")):
            for lba in (vol.start, vol.start+6):
                boot_sector = read(source, lba)
                if boot_sector[71:82] != label or u32(boot_sector,28) != vol.start:
                    raise ValueError("volume label or FAT partition offset mismatch")
            if read(source, vol.first)[:12] != label+b"\x08":
                raise ValueError("FAT root volume label mismatch")
        if slot_a.contents(b"AUTOBOOTTXT", 512) != AUTOBOOT or slot_b.find(b"AUTOBOOTTXT") or shared.find(b"OUROS   IMG"):
            raise ValueError("invalid boot selector or exchange layout")
        kernel = slot_a.contents(b"OUROS   IMG", release_limit)
        config = slot_a.contents(b"CONFIG  TXT", 65536)
        if len(kernel) < 64 or kernel[56:60] != b"ARM\x64" or kernel != slot_b.contents(b"OUROS   IMG", len(kernel)):
            raise ValueError("A/B kernel mismatch")
        if (b"kernel=ouros.img" not in config.lower().splitlines() or config != slot_b.contents(b"CONFIG  TXT", len(config)) or
                b"ouros.startup=shell" not in slot_a.contents(b"CMDLINE TXT", 512).split() or
                b"ouros.startup=resc" not in slot_b.contents(b"CMDLINE TXT", 512).split()):
            raise ValueError("A/B boot configuration mismatch")

        state = shared.contents(b"SLOTSTATBIN", SECTOR)
        if state != factory_state(kernel):
            raise ValueError("SLOTSTAT.BIN state or active kernel digest mismatch")
        if any(read(source, shared.start+offset) != state for offset in (2, 3)):
            raise ValueError("installer state mirrors differ from SLOTSTAT.BIN")

        magic, blocks, inode_start, bitmap, first_data, inodes, journal, journal_size, features = struct.unpack_from(
            "<8s8Q", read(source, data[1]))
        if (magic != b"OUROSFV7" or blocks != data[2]//8 or inode_start != 10 or journal != 8 or
                journal_size != 57 or features not in (3, 15) or not 2 <= inodes <= 4096 or
                bitmap != inode_start+inodes or first_data != bitmap+(blocks+32767)//32768 or first_data+1 >= blocks):
            raise ValueError("incompatible acceptance OurFS v7 layout")
        sentinel_inode = read(source, data[1]+(inode_start+1)*8)
        sentinel_tree = read(source, data[1]+first_data*8)
        sentinel_block = read(source, data[1]+(first_data+1)*8, 8)
        if (struct.unpack_from("<4Q", sentinel_inode) != (1, 1, len(SENTINEL), first_data) or
                sentinel_inode[32:96].split(b"\0", 1)[0] != b"acceptance.txt" or
                struct.unpack_from("<5Q", sentinel_tree) != (0, 1, 0, first_data+1, 1) or
                sentinel_tree[40:72] != hashlib.sha256(sentinel_block).digest() or
                sentinel_block[:len(SENTINEL)] != SENTINEL):
            raise ValueError("missing or damaged OurFS v7 acceptance sentinel")
        pin = shared.contents(b"TRUST   TXT", 128).strip()
        with tempfile.TemporaryDirectory() as tmp:
            for sequence in (2, 3):
                name = f"REL{sequence}    ORB".encode("ascii")
                verify_fixture(shared.contents(name, release_limit), sequence, kernel, config, pin, Path(tmp), repository)


class RejectRedirect(HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        raise ValueError("release URLs must address the HTTPS files directly")


def fetch(url, path, limit):
    parts=urlsplit(url)
    if parts.scheme!="https" or not parts.hostname or parts.username or parts.password:
        raise ValueError("release files require an HTTPS URL without embedded credentials")
    with build_opener(RejectRedirect()).open(url,timeout=30) as response, path.open("xb") as out:
        total=0
        while data:=response.read(65536):
            total+=len(data)
            if total>limit:
                raise ValueError("release response exceeds its size limit")
            out.write(data)


def stage_release(args):
    if not args.current.is_file() or args.output.exists() or not args.public_key.is_file():
        raise ValueError("use a regular source image, trusted public key, and new output path")
    with tempfile.TemporaryDirectory(dir=args.output.parent) as directory:
        work=Path(directory)
        if args.url:
            parts=urlsplit(args.url)
            if parts.query or parts.fragment:
                raise ValueError("release URL must be a direct image path without a query or fragment")
            candidate, manifest, signature = (work/name for name in ("candidate.img","release.json","release.sig"))
            fetch(args.url+".json",manifest,4096)
            fetch(args.url+".sig",signature,256)
            fetch(args.url,candidate,STAGE_BYTES)
        else:
            candidate, manifest, signature = args.candidate
            if not all(path.is_file() for path in (candidate,manifest,signature)):
                raise ValueError("use regular candidate, manifest and signature files")
        verify_candidate(candidate,manifest,signature,args.public_key,args.openssl)
        result=work/"staged.img"
        stage_b(args.current,candidate,result)
        os.link(result,args.output)
    print("PASS: signature and SHA-256 verified, slot B staged, and all bytes outside B preserved.")


def package(source, destination, acceptance=False, large_index=False):
    destination.parent.mkdir(parents=True,exist_ok=True)
    with tempfile.TemporaryDirectory(dir=destination.parent) as tmp:
        image = Path(tmp) / (destination.stem + ".img")
        if acceptance:
            format_v7 = runpy.run_path(str(Path(__file__).with_name("mkfs-v7.py")))["format_copy"]
            v7 = Path(tmp) / "base-v7.img"
            format_v7(source, v7, 32, sentinel=(b"acceptance.txt", SENTINEL),
                      data_mib=192 if large_index else None, path_cow=large_index, large_index=large_index)
            source = v7
        generate(source,image,acceptance)
        if acceptance:
            verify_acceptance(image)
        archive_image=runpy.run_path(str(Path(__file__).with_name("image-riscv64.py")))["archive_image"]
        expected=archive_image(destination,[image],size_limit=100000000)[image.name]
        with destination.open("rb") as data:
            archive_hash=digest(data)
        print(f"ZIP: {destination}\nSHA256 (uncompressed image): {expected}\nSHA256 (ZIP): {archive_hash}")


if __name__ == "__main__":
    import sys
    if sys.argv[1:2] == ["verify"]:
        parser = argparse.ArgumentParser(description="Validate a factory Pi 5 acceptance image without modifying it.")
        parser.add_argument("image", type=Path)
        args = parser.parse_args(sys.argv[2:])
        if not args.image.is_file():
            parser.error("expected a regular image file")
        try:
            verify_acceptance(args.image)
        except (OSError, ValueError) as error:
            parser.exit(1, f"Acceptance image rejected: {error}\n")
        print("PASS: acceptance partition layout, boot slots, installer state, and signed release fixtures.")
        sys.exit()
    if sys.argv[1:2]==["stage"]:
        parser=argparse.ArgumentParser(description="Stage a signed Pi 5 release in slot B on a separate regular image.")
        parser.add_argument("current",type=Path)
        parser.add_argument("output",type=Path)
        parser.add_argument("--public-key",required=True,type=Path)
        parser.add_argument("--openssl",default="openssl")
        inputs=parser.add_mutually_exclusive_group(required=True)
        inputs.add_argument("--url")
        inputs.add_argument("--candidate",nargs=3,type=Path,metavar=("IMAGE","MANIFEST","SIGNATURE"))
        stage_release(parser.parse_args(sys.argv[2:]))
        sys.exit()
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source",type=Path)
    parser.add_argument("archive",type=Path)
    parser.add_argument("--acceptance",action="store_true",help="Add fresh v7 /data, installer state and disposable signed releases.")
    parser.add_argument("--large-index",action="store_true",help="Use a 192 MiB indexed v7 /data in the acceptance image.")
    args=parser.parse_args()
    if args.archive.suffix.lower() != ".zip" or not args.source.is_file() or args.source.resolve()==args.archive.resolve():
        parser.error("provide a regular input image and a separate .zip output path")
    if args.large_index and not args.acceptance:
        parser.error("--large-index requires --acceptance")
    package(args.source,args.archive,args.acceptance,args.large_index)
