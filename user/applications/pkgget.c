#include "tls_net.h"
#include "http_download.h"
#include "http_net.h"
#include "trust_time.h"
#include "crypto.h"
#include "elf_app.h"
#include "tls13_keys.h"
#include "compress.h"
#include "ecdsa.h"
#include "package_format.h"
#include "ustar.h"
#include <string.h>

static bool signed_package_name(const char *name)
{
    size_t bytes = uos_length(name);
    return bytes > 5 && (crypto_equal(name + bytes - 5, ".opkg", 5) || crypto_equal(name + bytes - 5, ".OPKG", 5));
}
static bool repository_name(const char *name)
{
    size_t bytes = uos_length(name);
    return bytes >= 5 && (crypto_equal(name + bytes - 4, ".OPR", 4) || crypto_equal(name + bytes - 4, ".opr", 4));
}
static bool archive_name(const char *name)
{
    size_t bytes = uos_length(name);
    return bytes > 7 && (crypto_equal(name + bytes - 7, ".tar.gz", 7) || crypto_equal(name + bytes - 7, ".TAR.GZ", 7));
}
static bool signature_name(const char *name)
{
    size_t bytes = uos_length(name);
    return bytes >= 5 && (crypto_equal(name + bytes - 4, ".SIG", 4) || crypto_equal(name + bytes - 4, ".sig", 4));
}
static bool release_name(const char *name)
{
    size_t bytes = uos_length(name);
    return bytes >= 5 && (crypto_equal(name + bytes - 4, ".ORB", 4) || crypto_equal(name + bytes - 4, ".orb", 4));
}
static bool destination(const char *name, char path[38])
{
    size_t bytes = uos_length(name);
    if (!strcmp(name, "INDEX.SIG") || !strcmp(name, "DISCOVER.SIG") || !strcmp(name, "ROTATE.SIG")) {
        memcpy(path, "/data/", 6);
        memcpy(path + 6, name, bytes + 1);
        return true;
    }
    bool archive = archive_name(name), signed_package = signed_package_name(name), sig = signature_name(name),
         rel = release_name(name);
    if (bytes < 5 || bytes > 31 ||
        (!archive && !signed_package && !sig && !rel && !repository_name(name) &&
         !crypto_equal(name + bytes - 4, ".ELF", 4) && !crypto_equal(name + bytes - 4, ".elf", 4))) {
        return false;
    }
    for (size_t i = 0; i < bytes - (archive ? 7 : signed_package ? 5 : 4); ++i) {
        unsigned char c = (unsigned char)name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              (i && (c == '-' || c == '_')))) {
            return false;
        }
    }
    memcpy(path, "/data/", 6);
    memcpy(path + 6, name, bytes + 1);
    return true;
}

enum store_result { STORE_OK, STORE_EXISTS, STORE_IO, STORE_CLEANUP };

static enum store_result publish(
    const char *target, const unsigned char *data, size_t size, const unsigned char expected[32],
    const unsigned char nonce[8], bool overwrite)
{
    static const char hex[] = "0123456789abcdef";
    char directory[30] = "/data/.fetch-";
    for (unsigned i = 0; i < 8; ++i) {
        directory[13 + 2 * i] = hex[nonce[i] >> 4];
        directory[14 + 2 * i] = hex[nonce[i] & 15];
    }
    if (uos_mkdir(directory)) { return STORE_IO; }
    char stage[39];
    memcpy(stage, directory, 29);
    memcpy(stage + 29, "/file", 6);
    bool written = false;
    if (size > 32768) {
        written = uos_replace(stage, data, size) == (int64_t)size;
    } else {
        int64_t fd = uos_open(stage, UOS_WRITE | UOS_CREATE);
        written = fd >= 0;
        for (size_t at = 0; written && at < size;) {
            size_t n = size - at < 512 ? size - at : 512;
            written = uos_write_file((uint64_t)fd, data + at, n) == (int64_t)n;
            at += n;
        }
        if (fd >= 0 && uos_close((uint64_t)fd)) { written = false; }
    }

    enum store_result result = STORE_IO;
    unsigned char stored[32];
    if (written && !uos_filehash(stage, stored) && crypto_equal(expected, stored, sizeof(stored))) {
        int64_t move = overwrite ? uos_publish(stage, target) : uos_rename(stage, target);
        if (!move) {
            result = STORE_OK;
        } else if (move == UOS_EEXIST) {
            result = STORE_EXISTS;
        }
    }
    if (result != STORE_OK) { (void)uos_remove(stage, 0); }
    if (uos_remove(directory, 1) && result == STORE_OK) { result = STORE_CLEANUP; }
    return result;
}

static int publish_package(
    const char *path, const unsigned char *body, size_t bytes, const unsigned char expected[32],
    const unsigned char nonce[8], bool overwrite)
{
    bool repository = repository_name(path), archive = archive_name(path), signed_package = signed_package_name(path),
         rel = release_name(path);
    struct app_image_plan plan;
    if (repository &&
        (bytes < PACKAGE_HEADER_BYTES + PACKAGE_SIGNATURE_BYTES ||
         (!crypto_equal(body, PACKAGE_MAGIC, 8) && !crypto_equal(body, PACKAGE_MAGIC_V2, 8)))) {
        uos_puts("Repository header rejected.\n");
        return 1;
    }
    if (rel &&
        (bytes < PACKAGE_RELEASE_HEADER + PACKAGE_SIGNATURE_BYTES || !crypto_equal(body, PACKAGE_RELEASE_MAGIC, 8))) {
        uos_puts("Release bundle header rejected.\n");
        return 1;
    }
    if (!archive && !repository && !signed_package && !rel && app_elf_plan(body, bytes, &plan) != APP_ELF_OK) {
        uos_puts("Package ELF rejected by the OurOS loader rules.\n");
        return 1;
    }
    enum store_result result = publish(path, body, bytes, expected, nonce, overwrite);
    if (result == STORE_EXISTS) {
        uos_puts("Package destination already exists.\n");
        return 1;
    }
    if (result == STORE_IO) {
        uos_puts("Package staging or publication failed. Check /data.\n");
        return 1;
    }
    if (result == STORE_CLEANUP) { uos_puts("Package saved. The empty staging directory could not be removed.\n"); }
    uos_puts(
        archive                            ? "PASS: HTTPS gzip archive SHA-256 and ustar verified. Saved "
            : rel                          ? "PASS: HTTPS release bundle SHA-256 verified. Saved "
            : repository || signed_package ? "PASS: HTTPS repository SHA-256 verified. Saved "
                                           : "PASS: HTTPS package SHA-256 and ELF verified. Saved ");
    uos_puts(path);
    uos_puts("\n");
    return 0;
}
static int verify_and_publish(
    const char *path, const unsigned char *body, size_t bytes, const unsigned char expected[32],
    const unsigned char nonce[8], bool overwrite)
{
    unsigned char digest[32];
    tls13_hash(body, bytes, digest);
    if (!crypto_equal(digest, expected, sizeof(digest))) {
        uos_puts("Package SHA-256 mismatch.\n");
        return 1;
    }
    if (signature_name(path)) {
        bool valid_v1 = bytes == PACKAGE_INDEX_BYTES && crypto_equal(body, PACKAGE_INDEX_MAGIC, 8);
        bool valid_v2 = package_discovery_select(body, bytes, package_host_arch(), NULL);
        bool valid_rot = package_rotate_format_valid(body, bytes, NULL, NULL);
        bool ok = !strcmp(path, "/data/INDEX.SIG") ? valid_v1
            : !strcmp(path, "/data/DISCOVER.SIG")  ? valid_v2
            : !strcmp(path, "/data/ROTATE.SIG")    ? valid_rot
                                                   : (valid_v1 || valid_v2 || valid_rot);
        if (!ok) {
            uos_puts("Package index header rejected.\n");
            return 1;
        }
        enum store_result result = publish(path, body, bytes, digest, nonce, overwrite);
        if (result == STORE_EXISTS) {
            uos_puts("Package destination already exists.\n");
            return 1;
        }
        if (result == STORE_IO) {
            uos_puts("Package staging or publication failed. Check /data.\n");
            return 1;
        }
        if (result == STORE_CLEANUP) { uos_puts("Package saved. The empty staging directory could not be removed.\n"); }
        uos_puts(
            valid_rot ? "PASS: HTTPS key rotation record downloaded. Verify with pkgrotate.\n"
                      : "PASS: HTTPS package index downloaded. Verify its signature with pkginstall.\n");
        return 0;
    }
    if (signed_package_name(path)) {
        int64_t address =
            uos_mmap(NULL, PACKAGE_CATALOG_MAX, UOS_READ | UOS_WRITE, UOS_MAP_PRIVATE | UOS_MAP_ANON, 0, 0);
        if (address < 0) { return 1; }
        unsigned char *raw = (void *)(uintptr_t)address;
        size_t size;
        bool valid = gzip_unpack(body, bytes, raw, PACKAGE_CATALOG_MAX, &size) &&
            size >= PACKAGE_HEADER_BYTES + PACKAGE_SIGNATURE_BYTES &&
            (crypto_equal(raw, PACKAGE_MAGIC, 8) || crypto_equal(raw, PACKAGE_MAGIC_V2, 8));
        if (uos_munmap(raw, PACKAGE_CATALOG_MAX) || !valid) {
            uos_puts("Package catalog header rejected.\n");
            return 1;
        }
        return publish_package(path, body, bytes, expected, nonce, overwrite);
    }
    if (release_name(path)) { return publish_package(path, body, bytes, expected, nonce, overwrite); }
    if (bytes < 2 || body[0] != 0x1f || body[1] != 0x8b) {
        if (archive_name(path)) { return 1; }
        return publish_package(path, body, bytes, expected, nonce, overwrite);
    }
    int64_t address = uos_mmap(NULL, USTAR_LIMIT, UOS_READ | UOS_WRITE, UOS_MAP_PRIVATE | UOS_MAP_ANON, 0, 0);
    if (address < 0) { return 1; }
    unsigned char *plain = (void *)(uintptr_t)address;
    struct ustar_index index;
    size_t size;
    int result = 1;
    if (gzip_unpack(body, bytes, plain, USTAR_LIMIT, &size) && ustar_scan(plain, size, &index)) {
        if (archive_name(path)) {
            result = publish_package(path, body, bytes, expected, nonce, overwrite);
        } else {
            const char *leaf = path + 6;
            for (unsigned i = 0; i < index.count; ++i) {
                struct ustar_member member;
                ustar_member_at(plain, index.offsets[i], &member);
                if (member.directory || strcmp(member.path, leaf)) { continue; }
                const unsigned char *file = plain + index.offsets[i] + USTAR_BLOCK;
                tls13_hash(file, member.bytes, digest);
                result = publish_package(path, file, member.bytes, digest, nonce, overwrite);
                break;
            }
        }
    } else {
        uos_puts("Package gzip or ustar validation failed.\n");
    }
    return uos_munmap(plain, USTAR_LIMIT) ? 1 : result;
}

static int check_storage(void)
{
    static const char path[] = "/data/PKGTEST.ELF";
    struct uos_entry file;
    struct uos_fs_info before, after;
    if (!uos_stat(path, &file) || uos_statfs("/data", &before) || before.type != UOS_FS_SNAPSHOT ||
        before.version < 3) {
        return 3;
    }
    unsigned char fixture[1024] = {0}, digest[32], wrong[32], stored[32], nonce[8];
    uint64_t pid = (uint64_t)uos_getpid();
    for (unsigned i = 0; i < sizeof(nonce); ++i) { nonce[i] = (unsigned char)(pid >> (8 * i)); }
    int64_t fd = uos_open("/boot/HELLO.ELF", UOS_READ);
    if (fd < 0) { return 3; }
    size_t fixture_bytes = 0;
    int64_t read = 0;
    while (fixture_bytes < sizeof(fixture)) {
        size_t request = sizeof(fixture) - fixture_bytes;
        if (request > 512) { request = 512; }
        read = uos_read((uint64_t)fd, fixture + fixture_bytes, request);
        if (read <= 0) { break; }
        fixture_bytes += (size_t)read;
    }
    if (fixture_bytes == sizeof(fixture)) {
        unsigned char extra;
        read = uos_read((uint64_t)fd, &extra, 1);
    }
    if (uos_close((uint64_t)fd) || !fixture_bytes || read) { return 3; }
    /* Unmapped trailing bytes exercise the second staging write. */
    size_t size = sizeof(fixture);
    tls13_hash(fixture, size, digest);
    memcpy(wrong, digest, sizeof(wrong));
    wrong[0] ^= 1;
    if (!verify_and_publish(path, fixture, size, wrong, nonce, false) || !uos_stat(path, &file)) { return 3; }
    fixture[0] ^= 1;
    tls13_hash(fixture, size, wrong);
    if (!verify_and_publish(path, fixture, size, wrong, nonce, false) || !uos_stat(path, &file)) { return 3; }
    fixture[0] ^= 1;
    if (verify_and_publish(path, fixture, size, digest, nonce, false)) { return 3; }
    bool saved = publish(path, fixture, size, digest, nonce, false) == STORE_EXISTS && !uos_filehash(path, stored) &&
        crypto_equal(stored, digest, sizeof(stored));
    if (uos_remove(path, 0) || !saved) { return 3; }
    unsigned char archive[2560] = {0}, compressed[2944];
    if (!ustar_make_header(archive, "PKGTEST.ELF", (uint32_t)size, false)) { return 3; }
    memcpy(archive + USTAR_BLOCK, fixture, size);
    size_t packed;
    if (!gzip_pack(archive, sizeof(archive), compressed, sizeof(compressed), &packed)) { return 3; }
    tls13_hash(compressed, packed, wrong);
    if (verify_and_publish(path, compressed, packed, wrong, nonce, false) || uos_filehash(path, stored) ||
        !crypto_equal(stored, digest, sizeof(stored)) || uos_remove(path, 0)) {
        return 3;
    }
    const char bundle[] = "/data/PKGTEST.TAR.GZ";
    if (verify_and_publish(bundle, compressed, packed, wrong, nonce, false) || uos_filehash(bundle, stored) ||
        !crypto_equal(stored, wrong, sizeof(stored)) || uos_remove(bundle, 0) || uos_statfs("/data", &after) ||
        after.used_nodes != before.used_nodes) {
        return 3;
    }
    uos_puts("PASS: verified gzip package extraction and archive publication.\n");
    uos_puts("PASS: package staging preserved the destination, verified readback, and released its files.\n");
    return 0;
}

struct package_body {
    unsigned char *data;
    size_t capacity, used;
};
struct repository_install {
    struct uos_release_request request;
    unsigned char index_digest[32];
};

static bool collect_package(void *context, const void *data, size_t bytes)
{
    struct package_body *body = context;
    if (bytes > body->capacity - body->used) { return false; }
    memcpy(body->data + body->used, data, bytes);
    body->used += bytes;
    return true;
}

static int tls_fetch_http(
    const struct uos_tcp_peer *peer, const char *remote_path, void *buffer, size_t capacity, size_t *received,
    void *record)
{
    struct tls_net net = {0};
    enum tls13_auth_result auth = TLS13_AUTH_FORMAT;
    enum tls13_client_result result = TLS13_CLIENT_IO;
    int64_t policy = 0;
    struct package_body body = {buffer, capacity, 0};
    if (tls_net_open(&net, peer)) {
        struct tls13_io transport = tls_net_io(&net);
        struct tls13_channel tls;
        result = tls13_connect_http(&tls, &transport, PACKAGE_TLS_NAME, tls_net_check_pin, &policy, NULL, &auth);
        if (result == TLS13_CLIENT_OK) {
            if (record) { tls13_receive_buffer(&tls, record); }
            struct http_net link = {&net, &tls};
            struct http1_io http = http_net_io(&link);
            struct http1_message reply;
            unsigned char extra;
            bool ok = http1_get(&http, PACKAGE_TLS_NAME, remote_path, true) &&
                http1_headers(&http, &reply, false) == 1 && reply.status == 200 && !reply.content_encoded &&
                http1_body(&http, &reply, collect_package, &body) && body.used && http.first == http.last &&
                tls13_read(&tls, &extra, 1) == 0;
            if (!tls13_close(&tls) || !ok) { result = TLS13_CLIENT_RESPONSE; }
        }
    }
    tls_net_close(&net);
    if (result != TLS13_CLIENT_OK) { return tls_net_failure(result, auth, policy, net.error); }
    *received = body.used;
    return 0;
}

static bool
fetch_catalog(const struct uos_tcp_peer *peer, const char *path, unsigned char *buffer, size_t bytes, void *record)
{
    struct package_body body = {buffer, bytes, 0};
    char etag[128] = {0};
    for (unsigned attempt = 0; attempt < 4; ++attempt) {
        struct tls_net net = {0};
        if (!tls_net_open(&net, peer)) {
            (void)uos_sleep_ms(200);
            continue;
        }
        struct tls13_io transport = tls_net_io(&net);
        struct tls13_channel tls;
        enum tls13_auth_result auth;
        int64_t policy = 0;
        enum tls13_client_result result =
            tls13_connect_http(&tls, &transport, PACKAGE_TLS_NAME, tls_net_check_pin, &policy, NULL, &auth);
        if (result != TLS13_CLIENT_OK) {
            tls_net_close(&net);
            if (result == TLS13_CLIENT_IO) { continue; }
            (void)tls_net_failure(result, auth, policy, net.error);
            return false;
        }
        tls13_receive_buffer(&tls, record);
        struct http_net link = {&net, &tls};
        struct http1_io io = http_net_io(&link);
        struct http1_message reply;
        bool headers =
            http1_get_range(&io, PACKAGE_TLS_NAME, path, body.used, etag) && http1_headers(&io, &reply, false) == 1;
        bool accept = false;
        if (headers && reply.status == 200 && reply.has_length && reply.length == bytes && !reply.has_range &&
            !reply.chunked && !reply.content_encoded) {
            body.used = 0;
            memcpy(etag, reply.etag, sizeof(etag));
            accept = true;
        } else if (headers && http1_resume_reply(&reply, body.used, bytes, etag)) {
            uos_puts("Resuming verified catalog transfer.\n");
            accept = true;
        } else if (headers) {
            tls_net_close(&net);
            uos_puts("Catalog length or range validator rejected.\n");
            return false;
        }
        unsigned char extra;
        bool complete = accept && http1_body(&io, &reply, collect_package, &body) && io.first == io.last &&
            tls13_read(&tls, &extra, 1) == 0 && tls13_close(&tls);
        tls_net_close(&net);
        if (complete && body.used == bytes) { return true; }
        if (body.used == bytes || !http1_strong_etag(etag)) {
            body.used = 0;
            etag[0] = 0;
        }
    }
    uos_puts("Catalog transfer incomplete.\n");
    return false;
}

static int install_catalog(
    struct repository_install *install, const char *remote, const unsigned char *body, size_t bytes,
    const unsigned char expected[32], const unsigned char nonce[8])
{
    static const char hex[] = "0123456789abcdef";
    char dir[30] = "/data/.repo-";
    size_t at = strlen(dir);
    for (unsigned i = 0; i < 8; ++i) {
        dir[at++] = hex[nonce[i] >> 4];
        dir[at++] = hex[nonce[i] & 15];
    }
    dir[at] = 0;
    if (uos_mkdir(dir)) { return 1; }
    char *path = install->request.primary;
    memcpy(path, dir, at);
    const char *extension = signed_package_name(remote) ? "/catalog.opkg" : "/catalog.OPR";
    memcpy(path + at, extension, strlen(extension) + 1);
    unsigned char digest[32];
    bool good = uos_replace(path, body, bytes) == (int64_t)bytes && !uos_filehash(path, digest) &&
        crypto_equal(digest, expected, 32) &&
        !uos_call4(UOS_SYS_RELEASE, UOS_REL_PKG_INSTALL, (uintptr_t)&install->request, 0, 0);
    (void)uos_remove(path, 0);
    (void)uos_remove(dir, 1);
    uos_puts(
        good ? "PASS: signed repository selection installed.\n"
             : "Repository install rejected. Check trust, dependencies and storage.\n");
    return good ? 0 : 1;
}

static void print_hex_line(const char *prefix, const unsigned char *data, size_t n)
{
    static const char hex[] = "0123456789abcdef";
    uos_puts(prefix);
    for (size_t i = 0; i < n; ++i) {
        char pair[2] = {hex[data[i] >> 4], hex[data[i] & 15]};
        uos_write(pair, 2);
    }
}

static int run_discover(
    const struct uos_tcp_peer *peer, const unsigned char pin[32], const char *index_remote, const char *save_path,
    const char *index_save_path, size_t capacity, bool refresh, struct repository_install *install)
{
    size_t body_pages = (capacity + 4095u) & ~(size_t)4095u;
    size_t map_bytes = body_pages + (install ? TLS13_LARGE_RECORD_BYTES : 0);
    int64_t pages = uos_mmap(NULL, map_bytes, UOS_READ | UOS_WRITE, UOS_MAP_PRIVATE | UOS_MAP_ANON, 0, 0);
    if (pages < 0) {
        uos_puts("Package download buffer allocation failed.\n");
        return 1;
    }
    void *buf = (void *)(uintptr_t)pages;
    void *record = install ? (unsigned char *)buf + body_pages : NULL;
    size_t bytes = 0;
    int status = tls_fetch_http(peer, index_remote, buf, capacity, &bytes, NULL);
    if (!status && install) {
        unsigned char observed[32];
        tls13_hash(buf, bytes, observed);
        if (!crypto_equal(observed, install->index_digest, 32)) {
            uos_puts("Discovery index differs from expected SHA-256.\n");
            status = 1;
        }
    }
    if (!status) {
        const unsigned char *idx = buf;
        unsigned selected = PACKAGE_DISCOVERY_MAX;
        unsigned char key_hash[32], msg_hash[32];
        size_t signed_len = bytes >= PACKAGE_SIGNATURE_BYTES ? bytes - PACKAGE_SIGNATURE_BYTES : 0;
        if (!package_discovery_select(idx, bytes, package_host_arch(), &selected)) {
            uos_puts("Discovery index format rejected.\n");
            status = 1;
        } else {
            tls13_hash(idx + PACKAGE_DISCOVERY_KEY, 64, key_hash);
            tls13_hash(idx, signed_len, msg_hash);
            if (!crypto_equal(key_hash, pin, 32) ||
                !ecdsa_p256_verify(idx + PACKAGE_DISCOVERY_KEY, msg_hash, idx + signed_len, idx + signed_len + 32)) {
                uos_puts("Discovery index signer mismatch.\n");
                status = 1;
            }
        }
        if (!status) {
            unsigned count = idx[8];
            for (unsigned i = 0; i < count; ++i) {
                const unsigned char *row = idx + PACKAGE_DISCOVERY_HEADER + (size_t)i * PACKAGE_DISCOVERY_ROW;
                const char *arch = package_arch_name(row[0]);
                uos_puts("DISCOVER ");
                uos_puts(arch ? arch : "unknown");
                uos_puts(" ");
                uos_puts((const char *)(row + 40));
                uos_puts("\n");
            }
            if (selected >= count) {
                uos_puts("No compatible catalog for host architecture.\n");
                status = 1;
            } else {
                const unsigned char *row = idx + PACKAGE_DISCOVERY_HEADER + (size_t)selected * PACKAGE_DISCOVERY_ROW;
                uint32_t expected_bytes = package_u32_le(row + 4);
                unsigned char expected_sha[32];
                char remote[PACKAGE_DISCOVERY_PATH];
                memcpy(expected_sha, row + 8, 32);
                memcpy(remote, row + 40, sizeof(remote));
                print_hex_line("SELECTED ", expected_sha, 32);
                uos_puts(" ");
                uos_puts(package_arch_name(row[0]));
                uos_puts(" ");
                uos_puts(remote);
                uos_puts("\n");
                unsigned char nonce[8];
                if (uos_random(nonce, sizeof(nonce))) {
                    uos_puts("Package staging needs hardware randomness.\n");
                    status = 1;
                } else {
                    if (index_save_path) {
                        struct uos_entry exist;
                        unsigned char idx_hash[32];
                        tls13_hash(idx, bytes, idx_hash);
                        if ((!refresh && !uos_stat(index_save_path, &exist)) ||
                            publish(index_save_path, idx, bytes, idx_hash, nonce, refresh) != STORE_OK) {
                            if (!refresh && !uos_stat(index_save_path, &exist)) {
                                uos_puts("Package destination already exists.\n");
                            }
                            status = 1;
                        }
                        nonce[0] ^= 1;
                    }
                    if (!status && install) {
                        if (!expected_bytes || expected_bytes > capacity ||
                            (!signed_package_name(remote) && !repository_name(remote)) ||
                            !fetch_catalog(peer, remote, buf, expected_bytes, record)) {
                            status = 1;
                        } else {
                            unsigned char observed[32];
                            tls13_hash(buf, expected_bytes, observed);
                            if (!crypto_equal(observed, expected_sha, 32)) {
                                uos_puts("Package SHA-256 mismatch.\n");
                                status = 1;
                            } else {
                                status = install_catalog(install, remote, buf, expected_bytes, expected_sha, nonce);
                            }
                        }
                    } else if (!status && save_path) {
                        size_t cat_bytes = 0;
                        status = tls_fetch_http(peer, remote, buf, capacity, &cat_bytes, NULL);
                        if (!status && cat_bytes != expected_bytes) {
                            uos_puts("Discovered catalog size mismatch.\n");
                            status = 1;
                        }
                        if (!status) {
                            status = verify_and_publish(save_path, buf, cat_bytes, expected_sha, nonce, refresh);
                        }
                    }
                }
            }
        }
    }
    (void)uos_munmap(buf, map_bytes);
    return status;
}

int app_main(void)
{
    char address[24], port[8], hash[65], name[64], path[38], extra[PACKAGE_DISCOVERY_PATH];
    unsigned argc = uos_argc();
    if (argc == 2 && uos_arg(1, address, sizeof(address)) == 5 && crypto_equal(address, "check", 5)) {
        return check_storage();
    }
    struct uos_fs_info fs;
    struct uos_tcp_peer peer = {0};
    unsigned char expected[32];
    if ((argc == 7 || argc == 8) && uos_arg(1, address, sizeof(address)) > 0 && !strcmp(address, "acquire")) {
        struct repository_install install = {0};
        char identity[130], reference[256], index_remote[PACKAGE_DISCOVERY_PATH] = "/DISCOVER.SIG";
        struct uos_utc_time utc;
        if (uos_arg(2, address, sizeof(address)) <= 0 || uos_arg(3, port, sizeof(port)) <= 0 ||
            !tls_net_peer(address, port, &peer) || uos_arg(4, reference, sizeof(reference)) <= 0 ||
            reference[0] != '@' || uos_arg(5, install.request.target, sizeof(install.request.target)) <= 0 ||
            uos_arg(6, install.request.version, sizeof(install.request.version)) <= 0 ||
            (argc == 8 &&
             (uos_arg(7, index_remote, sizeof(index_remote)) <= 0 ||
              !package_discovery_path_valid(index_remote, sizeof(index_remote))))) {
            goto usage;
        }
        size_t identity_bytes;
        if (!tls_file(reference + 1, identity, sizeof(identity), &identity_bytes) || identity_bytes != 129 ||
            identity[64] != ':') {
            goto usage;
        }
        identity[64] = identity[129] = 0;
        if (!trust_parse_digest(identity, expected) || !trust_parse_digest(identity + 65, install.index_digest)) {
            goto usage;
        }
        if (uos_utc_time(&utc) || uos_statfs("/data", &fs) || fs.type != UOS_FS_SNAPSHOT || fs.version < 3 ||
            (fs.flags & UOS_FS_READONLY) || !fs.max_write_bytes) {
            uos_puts("Repository acquisition requires UTC and writable /data.\n");
            return 1;
        }
        size_t capacity = fs.max_write_bytes < PACKAGE_CATALOG_MAX ? (size_t)fs.max_write_bytes : PACKAGE_CATALOG_MAX;
        return run_discover(&peer, expected, index_remote, NULL, NULL, capacity, false, &install);
    }
    if (argc >= 5 && argc <= 7 && uos_arg(1, address, sizeof(address)) > 0 &&
        (!strcmp(address, "discover") || !strcmp(address, "refresh"))) {
        bool refresh = !strcmp(address, "refresh");
        char index_remote[PACKAGE_DISCOVERY_PATH] = "/DISCOVER.SIG", save_name[32], save_path[38], idx_path[38];
        if ((refresh && argc != 7) || uos_arg(2, address, sizeof(address)) <= 0 ||
            uos_arg(3, port, sizeof(port)) <= 0 || uos_arg(4, hash, sizeof(hash)) != 64 ||
            !tls_net_peer(address, port, &peer) || !trust_parse_digest(hash, expected) ||
            (argc >= 6 &&
             (uos_arg(5, index_remote, sizeof(index_remote)) <= 0 ||
              !package_discovery_path_valid(index_remote, sizeof(index_remote))))) {
            goto usage;
        }
        bool save_cat = argc >= 7;
        if (save_cat &&
            (uos_arg(6, save_name, sizeof(save_name)) <= 0 || !destination(save_name, save_path) ||
             (!signed_package_name(save_path) && !repository_name(save_path)))) {
            goto usage;
        }
        const char *idx_out = NULL;
        if (refresh || !save_cat) {
            memcpy(idx_path, "/data/DISCOVER.SIG", 19);
            idx_out = idx_path;
        } else {
            struct uos_entry exist;
            if (uos_stat("/data/DISCOVER.SIG", &exist)) {
                memcpy(idx_path, "/data/DISCOVER.SIG", 19);
                idx_out = idx_path;
            }
        }
        if (uos_statfs("/data", &fs) || fs.type != UOS_FS_SNAPSHOT || fs.version < 3 || (fs.flags & UOS_FS_READONLY) ||
            !fs.max_write_bytes) {
            uos_puts("Package download requires a writable /data v3 or later volume.\n");
            return 1;
        }
        struct uos_entry existing;
        if (!refresh &&
            ((save_cat && !uos_stat(save_path, &existing)) ||
             (!save_cat && idx_out && !uos_stat(idx_out, &existing)))) {
            uos_puts("Package destination already exists.\n");
            return 1;
        }
        struct uos_utc_time utc;
        if (uos_utc_time(&utc)) {
            uos_puts("Package certificate trust requires UTC.\n");
            return 1;
        }
        size_t capacity = fs.max_write_bytes < PACKAGE_MAX_BYTES ? (size_t)fs.max_write_bytes : PACKAGE_MAX_BYTES;
        return run_discover(
            &peer, expected, index_remote, save_cat ? save_path : NULL, idx_out, capacity, refresh, NULL);
    }
    if ((argc != 5 && argc != 6) || uos_arg(1, address, sizeof(address)) <= 0 || uos_arg(2, port, sizeof(port)) <= 0 ||
        uos_arg(3, hash, sizeof(hash)) != 64 || uos_arg(4, name, sizeof(name)) <= 0 ||
        !tls_net_peer(address, port, &peer) || !destination(name, path) || !trust_parse_digest(hash, expected) ||
        (argc == 6 && (uos_arg(5, extra, sizeof(extra)) <= 0 || !package_discovery_path_valid(extra, sizeof(extra))))) {
        goto usage;
    }
    if (uos_statfs("/data", &fs) || fs.type != UOS_FS_SNAPSHOT || fs.version < 3 || (fs.flags & UOS_FS_READONLY) ||
        !fs.max_write_bytes) {
        uos_puts("Package download requires a writable /data v3 or later volume.\n");
        return 1;
    }
    struct uos_entry existing;
    if (!uos_stat(path, &existing)) {
        uos_puts("Package destination already exists.\n");
        return 1;
    }
    struct uos_utc_time utc;
    if (uos_utc_time(&utc)) {
        uos_puts("Package certificate trust requires UTC.\n");
        return 1;
    }
    size_t cap_limit = release_name(path) ? PACKAGE_RELEASE_MAX_BYTES : PACKAGE_MAX_BYTES;
    size_t capacity = fs.max_write_bytes < cap_limit ? (size_t)fs.max_write_bytes : cap_limit;
    size_t body_bytes = (capacity + 4095u) & ~(size_t)4095u;
    size_t rec_bytes = (TLS13_LARGE_RECORD_BYTES + 4095u) & ~(size_t)4095u;
    size_t map_bytes = body_bytes + rec_bytes;
    int64_t pages = uos_mmap(NULL, map_bytes, UOS_READ | UOS_WRITE, UOS_MAP_PRIVATE | UOS_MAP_ANON, 0, 0);
    if (pages < 0) {
        uos_puts("Package download buffer allocation failed.\n");
        return 1;
    }

    unsigned char *buf = (unsigned char *)(uintptr_t)pages;
    void *rec_buf = buf + body_bytes;
    const char *remote_path = argc == 6 ? extra
        : !strcmp(name, "INDEX.SIG")    ? "/INDEX.SIG"
        : !strcmp(name, "DISCOVER.SIG") ? "/DISCOVER.SIG"
        : !strcmp(name, "ROTATE.SIG")   ? "/ROTATE.SIG"
                                        : "/package.elf";
    size_t got = 0;
    int status = tls_fetch_http(&peer, remote_path, buf, capacity, &got, rec_buf);
    if (!status) {
        unsigned char nonce[8];
        if (uos_random(nonce, sizeof(nonce))) {
            uos_puts("Package staging needs hardware randomness.\n");
            status = 1;
        } else {
            status = verify_and_publish(path, buf, got, expected, nonce, false);
        }
    }
    if (uos_munmap(buf, map_bytes)) { status = 1; }
    return status;
usage:
    uos_puts(
        "Usage: PKGGET <LAN IPv4> <TCP port> <SHA-256> <INDEX.SIG|DISCOVER.SIG|ROTATE.SIG|new-name.ELF|new-name.OPR|new-name.opkg|new-name.ORB|new-name.tar.gz> [/remote]\n"
        "       PKGGET discover <LAN IPv4> <TCP port> <SIGNER-PIN> [/DISCOVER.SIG [new-name.opkg|new-name.OPR]]\n"
        "       PKGGET acquire <LAN IPv4> <TCP port> @PINFILE NAME VERSION [/DISCOVER.SIG]\n");
    return 2;
}
