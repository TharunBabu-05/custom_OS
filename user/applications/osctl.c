#include "user.h"

static bool same(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

static bool copy_str(const char *src, char *dst, size_t cap)
{
    size_t n = uos_length(src);
    if (!n || n >= cap) { return false; }
    for (size_t i = 0; i <= n; ++i) { dst[i] = src[i]; }
    return true;
}

static bool parse_u64(const char *s, unsigned base, uint64_t *out)
{
    if (!s || !*s) { return false; }
    uint64_t v = 0;
    for (const char *p = s; *p; ++p) {
        if (*p < '0' || *p >= '0' + (char)base) { return false; }
        uint64_t next = v * base + (uint64_t)(*p - '0');
        if (next < v) { return false; }
        v = next;
    }
    *out = v;
    return true;
}

static bool parse_hex32(const char *s, unsigned char out[32])
{
    if (!s || uos_length(s) != 64) { return false; }
    for (unsigned i = 0; i < 32; ++i) {
        unsigned hi = 0, lo = 0;
        for (unsigned k = 0; k < 2; ++k) {
            char c = s[i * 2 + k];
            unsigned v = 0;
            if (c >= '0' && c <= '9') {
                v = (unsigned)(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                v = (unsigned)(c - 'a' + 10);
            } else if (c >= 'A' && c <= 'F') {
                v = (unsigned)(c - 'A' + 10);
            } else {
                return false;
            }
            if (!k) {
                hi = v;
            } else {
                lo = v;
            }
        }
        out[i] = (unsigned char)((hi << 4) | lo);
    }
    return true;
}

static void put_char(char c) { (void)uos_write(&c, 1); }

static void put_u64(uint64_t v)
{
    char buf[24];
    unsigned n = 0;
    do {
        buf[n++] = (char)('0' + (v % 10));
        v /= 10;
    } while (v);
    for (unsigned i = 0; i < n / 2; ++i) {
        char t = buf[i];
        buf[i] = buf[n - 1 - i];
        buf[n - 1 - i] = t;
    }
    (void)uos_write(buf, n);
}

static void put_octal(uint32_t v)
{
    char buf[16];
    unsigned n = 0;
    do {
        buf[n++] = (char)('0' + (v & 7u));
        v >>= 3;
    } while (v);
    (void)put_char('0');
    for (unsigned i = n; i; --i) { put_char(buf[i - 1]); }
}

static void put_hex(const unsigned char *data, unsigned bytes)
{
    static const char hex[] = "0123456789abcdef";
    for (unsigned i = 0; i < bytes; ++i) {
        put_char(hex[data[i] >> 4]);
        put_char(hex[data[i] & 15]);
    }
}

static const char *err_name(int64_t e)
{
    switch (e) {
        case UOS_EACCES: return "EACCES";
        case UOS_ENOENT: return "ENOENT";
        case UOS_EEXIST: return "EEXIST";
        case UOS_EBUSY: return "EBUSY";
        case UOS_EROFS: return "EROFS";
        case UOS_ENOSPC: return "ENOSPC";
        case UOS_EISDIR: return "EISDIR";
        case UOS_EBADF: return "EBADF";
        case UOS_EFAULT: return "EFAULT";
        default: return "ERROR";
    }
}

static int fail_err(const char *what, int64_t err)
{
    uos_puts("osctl: ");
    uos_puts(what);
    uos_puts(" failed err=");
    if (err < 0) {
        put_char('-');
        put_u64((uint64_t)(-err));
    } else {
        put_u64((uint64_t)err);
    }
    uos_puts(" (");
    uos_puts(err_name(err));
    uos_puts(")\n");
    return 1;
}

static const char *slot_state_name(uint32_t s)
{
    static const char *const names[] = {"steady", "staging", "trial", "recovered", "committing", "armed"};
    return s < sizeof(names) / sizeof(names[0]) ? names[s] : "unknown";
}

static void print_status(const struct uos_release_status *st)
{
    uos_puts("state=");
    uos_puts(slot_state_name(st->state));
    uos_puts(" active=");
    put_char(st->active_slot == 4 ? 'B' : 'A');
    uos_puts(" active_seq=");
    put_u64(st->active_sequence);
    uos_puts(" gen=");
    put_u64(st->generation);
    if (st->pending_slot) {
        uos_puts(" pending=");
        put_char(st->pending_slot == 4 ? 'B' : 'A');
        uos_puts(" attempts=");
        put_u64(st->attempts_left);
        uos_puts(" staged_seq=");
        put_u64(st->staged_sequence);
    }
    if (st->last_error) {
        uos_puts(" last_error=");
        put_u64(st->last_error);
    }
    uos_puts(" digest=");
    put_hex(st->active_digest, 8);
    uos_puts("\n");
}

static int usage(void)
{
    uos_puts(
        "Usage: OSCTL.ELF status [boot|nvme0] | install nvme0 [BUNDLE] [cut N]\n"
        "       OSCTL.ELF upgrade [boot|nvme0] BUNDLE [cut N] | commit|rollback [boot|nvme0]\n"
        "       OSCTL.ELF recover [boot|nvme0] [sync] | trust list|save|clear|set|add|drop|rotate ...\n"
        "       OSCTL.ELF pkg refresh|install ... | chown UID GID PATH | chmod OCTAL PATH | stat PATH\n");
    return 2;
}

static int handle_trust(int64_t argc, char args[6][256])
{
    if (argc < 3) { return usage(); }
    if (same(args[2], "list") && argc == 3) {
        struct uos_trust_info info;
        int64_t rc = uos_release(UOS_REL_TRUST_LIST, NULL, &info, sizeof(info));
        if (rc < 0) { return fail_err("trust list", rc); }
        uos_puts("trust epoch=");
        put_u64(info.epoch);
        uos_puts(" count=");
        put_u64(info.count);
        uos_puts("\n");
        for (unsigned i = 0; i < info.count && i < 4; ++i) {
            uos_puts("pin[");
            put_u64(i);
            uos_puts("]=");
            put_hex(info.pins[i], 32);
            uos_puts("\n");
        }
        return 0;
    }
    struct uos_release_request req = {0};
    unsigned op = 0;
    if (same(args[2], "save") && argc == 3) {
        op = UOS_REL_TRUST_SAVE;
    } else if (same(args[2], "clear") && argc == 3) {
        op = UOS_REL_TRUST_CLEAR;
    } else if ((same(args[2], "set") || same(args[2], "add") || same(args[2], "drop")) && argc == 4) {
        if (!parse_hex32(args[3], req.pin)) { return usage(); }
        op = same(args[2], "set") ? UOS_REL_TRUST_SET : (same(args[2], "add") ? UOS_REL_TRUST_ADD : UOS_REL_TRUST_DROP);
    } else if (same(args[2], "rotate") && argc == 4) {
        if (!copy_str(args[3], req.primary, sizeof(req.primary))) { return usage(); }
        op = UOS_REL_TRUST_ROTATE;
    } else {
        return usage();
    }
    int64_t rc = uos_release(op, &req, NULL, 0);
    if (rc < 0) { return fail_err(args[2], rc); }
    uos_puts("trust ");
    uos_puts(args[2]);
    uos_puts(" ok\n");
    return 0;
}

static int handle_pkg(int64_t argc, char args[6][256])
{
    if (argc < 4) { return usage(); }
    struct uos_release_request req = {0};
    if (!copy_str(args[3], req.primary, sizeof(req.primary))) { return usage(); }
    if (same(args[2], "refresh")) {
        if (argc == 5 && !copy_str(args[4], req.secondary, sizeof(req.secondary))) { return usage(); }
        if (argc > 5) { return usage(); }
        int64_t rc = uos_release(UOS_REL_PKG_REFRESH, &req, NULL, 0);
        if (rc < 0) { return fail_err("pkg refresh", rc); }
        uos_puts("pkg refresh ok\n");
        return 0;
    }
    if (same(args[2], "install")) {
        int64_t idx = 4;
        if (idx + 1 < argc && same(args[idx], "-i")) {
            if (!copy_str(args[idx + 1], req.secondary, sizeof(req.secondary))) { return usage(); }
            idx += 2;
        }
        if (idx < argc && !copy_str(args[idx++], req.target, sizeof(req.target))) { return usage(); }
        if (idx < argc && !copy_str(args[idx++], req.version, sizeof(req.version))) { return usage(); }
        if (idx != argc) { return usage(); }
        int64_t rc = uos_release(UOS_REL_PKG_INSTALL, &req, NULL, 0);
        if (rc < 0) { return fail_err("pkg install", rc); }
        uos_puts("pkg install ok\n");
        return 0;
    }
    return usage();
}

int app_main(void)
{
    int64_t argc = uos_argc();
    if (argc < 2 || argc > 6) { return usage(); }
    char args[6][256];
    for (int64_t i = 0; i < argc; ++i) {
        if (uos_arg((unsigned)i, args[i], sizeof(args[i])) <= 0) { return usage(); }
    }
    const char *verb = args[1];
    if (same(verb, "trust")) { return handle_trust(argc, args); }
    if (same(verb, "pkg")) { return handle_pkg(argc, args); }
    if (same(verb, "chown")) {
        uint64_t uid = 0, gid = 0;
        if (argc != 5 || !parse_u64(args[2], 10, &uid) || !parse_u64(args[3], 10, &gid) || uid > UINT32_MAX ||
            gid > UINT32_MAX) {
            return usage();
        }
        int64_t rc = uos_vfs_control(UOS_VFS_CHOWN, args[4], uid, gid);
        return rc < 0 ? fail_err("chown", rc) : 0;
    }
    if (same(verb, "chmod")) {
        uint64_t mode = 0;
        if (argc != 4 || !parse_u64(args[2], 8, &mode) || mode > 0777) { return usage(); }
        int64_t rc = uos_vfs_control(UOS_VFS_CHMOD, args[3], mode, 0);
        return rc < 0 ? fail_err("chmod", rc) : 0;
    }
    if (same(verb, "stat")) {
        if (argc != 3) { return usage(); }
        struct uos_file_metadata meta = {0};
        int64_t rc = uos_vfs_control(UOS_VFS_STAT, args[2], (uintptr_t)&meta, sizeof(meta));
        if (rc < 0) { return fail_err("stat", rc); }
        uos_puts("mode=");
        put_octal(meta.mode);
        uos_puts(" uid=");
        put_u64(meta.uid);
        uos_puts(" gid=");
        put_u64(meta.gid);
        uos_puts(" bytes=");
        put_u64(meta.bytes);
        uos_puts("\n");
        return 0;
    }
    struct uos_release_request req = {0};
    if (!copy_str("boot", req.target, sizeof(req.target))) { return 2; }
    int64_t idx = 2;
    if (idx < argc && (same(args[idx], "boot") || same(args[idx], "nvme0"))) {
        if (!copy_str(args[idx], req.target, sizeof(req.target))) { return 2; }
        ++idx;
    }
    unsigned op = 0;
    if (same(verb, "status")) {
        if (idx != argc) { return usage(); }
        op = UOS_REL_OS_STATUS;
    } else if (same(verb, "install")) {
        op = UOS_REL_OS_INSTALL;
        if (idx < argc && !same(args[idx], "cut")) {
            if (!copy_str(args[idx], req.primary, sizeof(req.primary))) { return usage(); }
            ++idx;
        }
        if (idx + 2 == argc && same(args[idx], "cut")) {
            uint64_t c = 0;
            if (!parse_u64(args[idx + 1], 10, &c) || c > UINT32_MAX) { return usage(); }
            req.cut_step = (uint32_t)c;
            idx += 2;
        }
        if (idx != argc) { return usage(); }
    } else if (same(verb, "upgrade")) {
        op = UOS_REL_OS_UPGRADE;
        if (idx >= argc || !copy_str(args[idx], req.primary, sizeof(req.primary))) { return usage(); }
        ++idx;
        if (idx + 2 == argc && same(args[idx], "cut")) {
            uint64_t c = 0;
            if (!parse_u64(args[idx + 1], 10, &c) || !c || c > UINT32_MAX) { return usage(); }
            req.cut_step = (uint32_t)c;
            idx += 2;
        }
        if (idx != argc) { return usage(); }
    } else if (same(verb, "commit") || same(verb, "rollback")) {
        if (idx != argc) { return usage(); }
        op = same(verb, "commit") ? UOS_REL_OS_COMMIT : UOS_REL_OS_ROLLBACK;
    } else if (same(verb, "recover")) {
        if (idx + 1 == argc && same(args[idx], "sync")) {
            req.flags = 1;
            ++idx;
        }
        if (idx != argc) { return usage(); }
        op = UOS_REL_OS_RECOVER;
    } else {
        return usage();
    }
    struct uos_release_status st = {0};
    int64_t rc = uos_release(op, &req, &st, sizeof(st));
    if (rc < 0) { return fail_err(verb, rc); }
    print_status(&st);
    return 0;
}
