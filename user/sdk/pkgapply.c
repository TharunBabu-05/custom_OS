/* Install a native executable or portable Wasm module from a pinned OUROSRP2 catalog. */
#include "user.h"
#include "libc.h"
#include "ecdsa.h"
#include "sha256.h"

enum { CATALOG_MAX = 65536, MEMBER_MAX = 49152, HEADER = 80, SIGNATURE = 64, IDENTITY = 33, MEMBER = 60 };
#if defined(__aarch64__)
enum { ARCH = 1, MACHINE = 183 };
#elif defined(__x86_64__)
enum { ARCH = 2, MACHINE = 62 };
#elif defined(__riscv) && __riscv_xlen == 64
enum { ARCH = 3, MACHINE = 243 };
#else
#error Unsupported package target
#endif

static void digest(const void *bytes, size_t length, unsigned char out[32])
{
    struct sha256 state;
    sha256_init(&state);
    sha256_update(&state, bytes, length);
    sha256_final(&state, out);
}

static bool pin_matches(const unsigned char *key, const char *pin)
{
    static const char hex[] = "0123456789abcdef";
    unsigned char hash[32];
    if (strlen(pin) != 64) { return false; }
    digest(key, 64, hash);
    for (unsigned i = 0; i < 32; ++i) {
        if (tolower(pin[2 * i]) != hex[hash[i] >> 4] || tolower(pin[2 * i + 1]) != hex[hash[i] & 15]) { return false; }
    }
    return true;
}

static int install(
    const unsigned char *blob, size_t bytes, const unsigned char *identity, const char *pin, const char *destination)
{
    size_t end = bytes - SIGNATURE, at = HEADER;
    unsigned char hash[32];
    if (memcmp(blob, "OUROSRP2", 8) || !blob[8] || blob[8] > 16 || memcmp(blob + 9, "\0\0\0\0\0\0\0", 7) ||
        !pin_matches(blob + 16, pin)) {
        return 1;
    }
    digest(blob, end, hash);
    if (!ecdsa_p256_verify(blob + 16, hash, blob + end, blob + end + 32)) { return 1; }

    const unsigned char *selected = NULL;
    size_t selected_bytes = 0;
    size_t destination_bytes = strlen(destination);
    bool wasm = destination_bytes > 5 && !strcmp(destination + destination_bytes - 5, ".wasm");
    struct sdk_abi_info host;
    (void)uos_abi_query(&host);
    for (unsigned i = 0; i < blob[8]; ++i) {
        if (end - at < IDENTITY + 3) { return 1; }
        const unsigned char *row = blob + at;
        unsigned arch = row[IDENTITY], files = row[IDENTITY + 1], deps = row[IDENTITY + 2];
        at += IDENTITY + 3;
        if (arch > 3 || !files || files > 4 || deps > 3 || end - at < deps * IDENTITY) { return 1; }
        at += deps * IDENTITY;
        bool matches = arch == (wasm ? PACKAGE_ARCH_ANY : ARCH) && !memcmp(row, identity, IDENTITY);
        if (matches && (files > 3 || deps || selected)) { return 1; }
        bool compatible = false, licensed = false;
        for (unsigned n = 0; n < files; ++n) {
            if (end - at < MEMBER) { return 1; }
            const unsigned char *member = blob + at;
            uint32_t length = 0;
            for (unsigned j = 0; j < 4; ++j) { length |= (uint32_t)member[24 + j] << (8 * j); }
            at += MEMBER;
            if (length > MEMBER_MAX || length > end - at) { return 1; }
            if (matches) {
                static const char native_name[24] = "main.elf", wasm_name[24] = "main.wasm",
                                  compat_name[24] = "compat.txt", license_name[24] = "license.txt";
                const unsigned char *elf = blob + at;
                digest(elf, length, hash);
                if (memcmp(member + 28, hash, 32)) { return 1; }
                if (!memcmp(member, compat_name, sizeof(compat_name))) {
                    char reason[SDK_REASON_MAX];
                    if (compatible) { return 1; }
                    if (!sdk_compat_check((const char *)elf, length, &host, reason)) {
                        uos_puts("Package incompatible: ");
                        uos_puts(reason);
                        uos_puts("\n");
                        return 5;
                    }
                    compatible = true;
                } else if (!memcmp(member, license_name, sizeof(license_name))) {
                    if (licensed || !length) { return 1; }
                    licensed = true;
                } else {
                    if (selected || memcmp(member, wasm ? wasm_name : native_name, sizeof(native_name))) { return 1; }
                    if (wasm ? (length < 8 || memcmp(elf, "\0asm\1\0\0\0", 8))
                             : (length < 64 || memcmp(elf, "\177ELF\2\1\1", 7) || elf[18] != MACHINE || elf[19])) {
                        return 1;
                    }
                    selected = elf;
                    selected_bytes = length;
                }
            }
            at += length;
        }
        if (matches && (!selected || (wasm && !compatible))) { return 1; }
    }
    if (at != end) { return 1; }
    if (!selected) {
        uos_puts("No matching package architecture.\n");
        return 2;
    }
    if (uos_replace(destination, selected, selected_bytes) != (int64_t)selected_bytes || uos_sync()) { return 3; }
    uos_puts(wasm ? "Signed Wasm module installed.\n" : "Signed service installed.\n");
    return 0;
}

int app_main(void)
{
    char path[128], destination[128], pin[65], pin_path[128];
    unsigned char identity[IDENTITY] = {0};
    if (uos_argc() != 6 || uos_arg(1, path, sizeof(path)) <= 0 || uos_arg(2, pin_path, sizeof(pin_path)) <= 0 ||
        uos_arg(3, (char *)identity, 17) <= 0 || uos_arg(4, (char *)identity + 17, 16) <= 0 ||
        uos_arg(5, destination, sizeof(destination)) <= 0 || strncmp(destination, "/data/", 6)) {
        uos_puts("Usage: pkgapply CATALOG TRUST_FILE NAME VERSION /data/SERVICE.ELF|module.wasm\n");
        return 4;
    }
    int64_t trust = uos_open(pin_path, UOS_READ);
    if (trust < 0) { return 4; }
    int64_t pin_bytes = uos_read((uint64_t)trust, pin, sizeof(pin));
    if (uos_close((uint64_t)trust) || pin_bytes != 64) { return 4; }
    pin[64] = 0;
    int64_t fd = uos_open(path, UOS_READ);
    if (fd < 0) { return 4; }
    struct uos_file_info info;
    if (uos_fstat((uint64_t)fd, &info) || info.bytes < HEADER + SIGNATURE || info.bytes > CATALOG_MAX) {
        uos_close((uint64_t)fd);
        return 4;
    }
    size_t mapped = ((size_t)info.bytes + 4095) & ~(size_t)4095;
    int64_t addr = uos_mmap(NULL, mapped, UOS_READ | UOS_WRITE, UOS_MAP_PRIVATE | UOS_MAP_ANON, 0, 0);
    if (addr < 0) {
        uos_close((uint64_t)fd);
        return 4;
    }
    unsigned char *blob = (void *)(uintptr_t)addr;
    size_t used = 0;
    while (used < info.bytes) {
        size_t ask = info.bytes - used;
        if (ask > 512) { ask = 512; }
        int64_t n = uos_read((uint64_t)fd, blob + used, ask);
        if (n <= 0) { break; }
        used += (size_t)n;
    }
    int64_t close_result = uos_close((uint64_t)fd);
    int status = used == info.bytes && !close_result ? install(blob, used, identity, pin, destination) : 4;
    uos_munmap(blob, mapped);
    if (status == 1) { uos_puts("Invalid catalog or signing key.\n"); }
    return status;
}
