#include "trust_time.h"
#include "pinned_cert.h"
#include "crypto.h"
#include "vfs.h"
#include "app_args.h"
#include "console.h"

bool trust_bundle_command(const char *line)
{
    static const char verb[] = "trustbundle";
    size_t i = 0;
    while (verb[i] && line[i] == verb[i]) { ++i; }
    if (verb[i] || (line[i] && line[i] != ' ')) { return false; }
    struct app_args args;
    unsigned char expected[32], actual[32];
    static unsigned char bundle[TLS13_BUNDLE_MAX];
    struct tls13_certificate roots[TLS13_CERT_CHAIN_MAX];
    struct utc_sample now;
    size_t bytes = 0;
    uint64_t size;
    if (!app_args_parse(line, &args) || args.count != 3 || system_utc(&now) != UTC_OK ||
        !trust_parse_digest(args.bytes + args.offset[2], expected) ||
        vfs_file_bytes(args.bytes + args.offset[1], &size) != FS_OK || size > sizeof(bundle) ||
        vfs_read(args.bytes + args.offset[1], 0, bundle, sizeof(bundle), &bytes) != FS_OK || bytes != size) {
        console_write("Usage: trustbundle ABSOLUTE_PATH SHA256 (set UTC first).\n");
        return true;
    }
    struct sha256 hash;
    sha256_init(&hash);
    sha256_update(&hash, bundle, bytes);
    sha256_final(&hash, actual);
    if (!crypto_equal(expected, actual, sizeof(actual)) || !x509_read_bundle(bundle, bytes, now.seconds, roots)) {
        console_write("TLS trust bundle rejected.\n");
        return true;
    }
    bool ok = vfs_write(TLS13_BUNDLE_PATH, bundle, bytes) == FS_OK && vfs_data_sync() == FS_OK;
    console_write(ok ? "TLS trust bundle installed.\n" : "TLS trust bundle storage error.\n");
    return true;
}
