#include "host_assert.h"
#include <string.h>
#include "package_format.h"
#include "sdk_caps.h"

static void put_row(unsigned char *row, unsigned arch, uint32_t size, const char *path)
{
    memset(row, 0, PACKAGE_DISCOVERY_ROW);
    row[0] = (unsigned char)arch;
    row[1] = PACKAGE_DISCOVERY_KIND_CATALOG;
    package_put_u32_le(row + 4, size);
    for (unsigned i = 0; i < 32; ++i) { row[8 + i] = (unsigned char)(0x10u + i + arch); }
    memcpy(row + 40, path, strlen(path));
}

static void check_arch_helpers(void)
{
    unsigned arch = 99;
    assert(package_arch_parse("any", &arch) && arch == PACKAGE_ARCH_ANY);
    assert(package_arch_parse("aarch64", &arch) && arch == PACKAGE_ARCH_AARCH64);
    assert(package_arch_parse("arm64", &arch) && arch == PACKAGE_ARCH_AARCH64);
    assert(package_arch_parse("x86_64", &arch) && arch == PACKAGE_ARCH_X86_64);
    assert(package_arch_parse("amd64", &arch) && arch == PACKAGE_ARCH_X86_64);
    assert(package_arch_parse("riscv64", &arch) && arch == PACKAGE_ARCH_RISCV64);
    assert(package_arch_parse("rv64", &arch) && arch == PACKAGE_ARCH_RISCV64);
    assert(
        !package_arch_parse("mips64", &arch) && !package_arch_parse(NULL, &arch) && !package_arch_parse("any", NULL));
    assert(!strcmp(package_arch_name(PACKAGE_ARCH_ANY), "any"));
    assert(!strcmp(package_arch_name(PACKAGE_ARCH_AARCH64), "aarch64"));
    assert(!strcmp(package_arch_name(PACKAGE_ARCH_X86_64), "x86_64"));
    assert(!strcmp(package_arch_name(PACKAGE_ARCH_RISCV64), "riscv64"));
    assert(package_arch_name(PACKAGE_ARCH_MAX + 1) == NULL);
    assert(package_arch_elf_machine(PACKAGE_ARCH_AARCH64) == 183u);
    assert(package_arch_elf_machine(PACKAGE_ARCH_X86_64) == 62u);
    assert(package_arch_elf_machine(PACKAGE_ARCH_RISCV64) == 243u);
    assert(package_arch_elf_machine(PACKAGE_ARCH_ANY) == 0u);
    assert(package_arch_from_elf_machine(183u) == PACKAGE_ARCH_AARCH64);
    assert(package_arch_from_elf_machine(62u) == PACKAGE_ARCH_X86_64);
    assert(package_arch_from_elf_machine(243u) == PACKAGE_ARCH_RISCV64);
    assert(package_arch_from_elf_machine(40u) == PACKAGE_ARCH_ANY);
}

static void check_paths(void)
{
    assert(package_discovery_path_valid("/DISCOVER.SIG", PACKAGE_DISCOVERY_PATH));
    assert(package_discovery_path_valid("/repo/a-b_1.opkg", PACKAGE_DISCOVERY_PATH));
    assert(package_discovery_path_valid("/a", PACKAGE_DISCOVERY_PATH));
    assert(!package_discovery_path_valid(NULL, PACKAGE_DISCOVERY_PATH));
    assert(!package_discovery_path_valid("/", PACKAGE_DISCOVERY_PATH));
    assert(!package_discovery_path_valid("DISCOVER.SIG", PACKAGE_DISCOVERY_PATH));
    assert(!package_discovery_path_valid("/repo/", PACKAGE_DISCOVERY_PATH));
    assert(!package_discovery_path_valid("/repo//a.opkg", PACKAGE_DISCOVERY_PATH));
    assert(!package_discovery_path_valid("/repo/../a.opkg", PACKAGE_DISCOVERY_PATH));
    assert(!package_discovery_path_valid("/repo/a b.opkg", PACKAGE_DISCOVERY_PATH));
    char too_long[PACKAGE_DISCOVERY_PATH + 4];
    too_long[0] = '/';
    memset(too_long + 1, 'a', PACKAGE_DISCOVERY_PATH - 1);
    too_long[PACKAGE_DISCOVERY_PATH] = 0;
    assert(!package_discovery_path_valid(too_long, PACKAGE_DISCOVERY_PATH));
}

static void check_discovery_select(void)
{
    unsigned char buf[PACKAGE_DISCOVERY_BYTES_MAX];
    memset(buf, 0, sizeof(buf));
    memcpy(buf, PACKAGE_INDEX_V2_MAGIC, 8);
    buf[8] = 3;
    put_row(buf + PACKAGE_DISCOVERY_HEADER + 0 * PACKAGE_DISCOVERY_ROW, PACKAGE_ARCH_ANY, 512, "/any.opkg");
    put_row(buf + PACKAGE_DISCOVERY_HEADER + 1 * PACKAGE_DISCOVERY_ROW, PACKAGE_ARCH_X86_64, 1024, "/x64.opkg");
    put_row(buf + PACKAGE_DISCOVERY_HEADER + 2 * PACKAGE_DISCOVERY_ROW, PACKAGE_ARCH_AARCH64, 2048, "/arm64.opkg");
    size_t total = PACKAGE_DISCOVERY_HEADER + 3u * PACKAGE_DISCOVERY_ROW + PACKAGE_SIGNATURE_BYTES;

    unsigned best = PACKAGE_DISCOVERY_MAX;
    assert(package_discovery_select(buf, total, PACKAGE_ARCH_AARCH64, &best) && best == 2);
    assert(package_discovery_select(buf, total, PACKAGE_ARCH_X86_64, &best) && best == 1);
    assert(package_discovery_select(buf, total, PACKAGE_ARCH_RISCV64, &best) && best == 0);

    /* Foreign-only catalog produces valid parse with best == PACKAGE_DISCOVERY_MAX. */
    buf[8] = 1;
    put_row(buf + PACKAGE_DISCOVERY_HEADER, PACKAGE_ARCH_X86_64, 1024, "/x64.opkg");
    size_t one_total = PACKAGE_DISCOVERY_HEADER + PACKAGE_DISCOVERY_ROW + PACKAGE_SIGNATURE_BYTES;
    assert(package_discovery_select(buf, one_total, PACKAGE_ARCH_RISCV64, &best) && best == PACKAGE_DISCOVERY_MAX);

    /* Reject malformed headers, sizes, padding, and paths. */
    assert(!package_discovery_select(buf, one_total - 1, PACKAGE_ARCH_X86_64, &best));
    assert(!package_discovery_select(buf, one_total + 1, PACKAGE_ARCH_X86_64, &best));
    buf[8] = 0;
    assert(
        !package_discovery_select(buf, PACKAGE_DISCOVERY_HEADER + PACKAGE_SIGNATURE_BYTES, PACKAGE_ARCH_X86_64, &best));
    buf[8] = PACKAGE_DISCOVERY_MAX + 1;
    assert(!package_discovery_select(buf, one_total, PACKAGE_ARCH_X86_64, &best));
    buf[8] = 1;
    buf[9] = 1;
    assert(!package_discovery_select(buf, one_total, PACKAGE_ARCH_X86_64, &best));
    buf[9] = 0;
    buf[0] = 'X';
    assert(!package_discovery_select(buf, one_total, PACKAGE_ARCH_X86_64, &best));
    memcpy(buf, PACKAGE_INDEX_V2_MAGIC, 8);

    unsigned char *row = buf + PACKAGE_DISCOVERY_HEADER;
    row[0] = PACKAGE_ARCH_MAX + 1;
    assert(!package_discovery_select(buf, one_total, PACKAGE_ARCH_X86_64, &best));
    row[0] = PACKAGE_ARCH_X86_64;
    row[1] = 2;
    assert(!package_discovery_select(buf, one_total, PACKAGE_ARCH_X86_64, &best));
    row[1] = PACKAGE_DISCOVERY_KIND_CATALOG;
    row[2] = 1;
    assert(!package_discovery_select(buf, one_total, PACKAGE_ARCH_X86_64, &best));
    row[2] = 0;
    package_put_u32_le(row + 4, 143);
    assert(!package_discovery_select(buf, one_total, PACKAGE_ARCH_X86_64, &best));
    package_put_u32_le(row + 4, PACKAGE_CATALOG_MAX + 1);
    assert(!package_discovery_select(buf, one_total, PACKAGE_ARCH_X86_64, &best));
    package_put_u32_le(row + 4, 1024);
    row[40 + 55] = 'z';
    assert(!package_discovery_select(buf, one_total, PACKAGE_ARCH_X86_64, &best));
    row[40 + 55] = 0;
    row[40 + 20] = '!';
    assert(!package_discovery_select(buf, one_total, PACKAGE_ARCH_X86_64, &best));
}

static void check_rotation_and_release(void)
{
    unsigned char rot[PACKAGE_ROTATE_BYTES];
    memset(rot, 0, sizeof(rot));
    memcpy(rot, PACKAGE_ROTATE_MAGIC, 8);
    package_put_u32_le(rot + 8, 1);
    package_put_u32_le(rot + 12, PACKAGE_ROTATE_RETIRE_OLD);
    for (unsigned i = 0; i < 64; ++i) {
        rot[PACKAGE_ROTATE_HEADER + i] = (unsigned char)(i + 1);
        rot[PACKAGE_ROTATE_HEADER + 64 + i] = (unsigned char)(i + 65);
    }
    uint32_t seq = 0, flags = 0;
    assert(
        package_rotate_format_valid(rot, sizeof(rot), &seq, &flags) && seq == 1 && flags == PACKAGE_ROTATE_RETIRE_OLD);
    assert(!package_rotate_format_valid(rot, sizeof(rot) - 1, &seq, &flags));
    rot[0] = 'X';
    assert(!package_rotate_format_valid(rot, sizeof(rot), &seq, &flags));
    memcpy(rot, PACKAGE_ROTATE_MAGIC, 8);
    package_put_u32_le(rot + 8, 0);
    assert(!package_rotate_format_valid(rot, sizeof(rot), &seq, &flags));
    package_put_u32_le(rot + 8, 2);
    package_put_u32_le(rot + 12, 2);
    assert(!package_rotate_format_valid(rot, sizeof(rot), &seq, &flags));
    package_put_u32_le(rot + 12, 0);
    rot[PACKAGE_ROTATE_HEADER - 1] = 1;
    assert(!package_rotate_format_valid(rot, sizeof(rot), &seq, &flags));
    rot[PACKAGE_ROTATE_HEADER - 1] = 0;
    memcpy(rot + PACKAGE_ROTATE_HEADER + 64, rot + PACKAGE_ROTATE_HEADER, 64);
    assert(!package_rotate_format_valid(rot, sizeof(rot), &seq, &flags));

    assert(package_release_path_valid("OUROS.IMG", PACKAGE_RELEASE_PATH));
    assert(package_release_path_valid("CONFIG.TXT", PACKAGE_RELEASE_PATH));
    assert(package_release_path_valid("SUB/FILE_1.BIN", PACKAGE_RELEASE_PATH));
    assert(!package_release_path_valid("", PACKAGE_RELEASE_PATH));
    assert(!package_release_path_valid("/OUROS.IMG", PACKAGE_RELEASE_PATH));
    assert(!package_release_path_valid("SUB/../OUROS.IMG", PACKAGE_RELEASE_PATH));
    assert(!package_release_path_valid("SUB//FILE", PACKAGE_RELEASE_PATH));
    assert(!package_release_path_valid("BAD\\FILE", PACKAGE_RELEASE_PATH));
    assert(!package_release_path_valid("WITH SPACE", PACKAGE_RELEASE_PATH));
    char unterminated[PACKAGE_RELEASE_PATH];
    memset(unterminated, 'A', sizeof(unterminated));
    assert(!package_release_path_valid(unterminated, sizeof(unterminated)));
}

static void check_sdk_caps(void)
{
    struct sdk_abi_info info;
    static const char abi[] = "sdk_version=1\nsyscall_abi=1\narch=aarch64\nfeatures=native,posix,gui,canvas,v7\n";
    assert(sdk_abi_parse(abi, strlen(abi), &info));
    assert(info.sdk_version == 1 && info.syscall_abi == 1 && info.arch == PACKAGE_ARCH_AARCH64);
    assert(sdk_abi_has(&info, "posix") && sdk_abi_has(&info, "v7") && !sdk_abi_has(&info, "vulkan"));
    assert(!sdk_abi_has(&info, "v") && !sdk_abi_has(&info, "pos"));
    char live[SDK_CAPS_TEXT_MAX];
    struct sdk_abi_info report;
    size_t live_bytes = sdk_abi_report(live, true);
    assert(live_bytes < sizeof(live) && sdk_abi_parse(live, live_bytes, &report));
    assert(report.syscall_abi_minor == OUROS_SYSCALL_ABI_MINOR && sdk_abi_has(&report, "v7"));
    static const char legacy_minor[] = "sdk_version=1\nsyscall_abi=1\narch=aarch64\nfeatures=native,abi_v1_1\n";
    assert(sdk_abi_parse(legacy_minor, strlen(legacy_minor), &report) && report.syscall_abi_minor == 1);
    char reason[SDK_REASON_MAX];
    const char *good = "sdk=1\nabi=1\narch=aarch64\nrequires=gui,v7\n";
    assert(sdk_compat_check(good, strlen(good), &info, reason) && !reason[0]);
    const char *any_ok = "arch=any\nrequires=native\n";
    assert(sdk_compat_check(any_ok, strlen(any_ok), &info, reason));
    const char *bad_sdk = "sdk=2\n";
    assert(!sdk_compat_check(bad_sdk, strlen(bad_sdk), &info, reason) && strstr(reason, "sdk=2"));
    const char *bad_abi = "abi=3\n";
    assert(!sdk_compat_check(bad_abi, strlen(bad_abi), &info, reason) && strstr(reason, "abi=3"));
    const char *bad_arch = "arch=riscv64\n";
    assert(!sdk_compat_check(bad_arch, strlen(bad_arch), &info, reason) && strstr(reason, "riscv64"));
    const char *bad_feat = "requires=gui,vulkan\n";
    assert(!sdk_compat_check(bad_feat, strlen(bad_feat), &info, reason) && strstr(reason, "vulkan"));
    const char *malformed = "bogus=1\n";
    assert(!sdk_compat_check(malformed, strlen(malformed), &info, reason) && strstr(reason, "invalid compat.txt"));
    const char *empty_req = "requires=\n";
    assert(!sdk_compat_check(empty_req, strlen(empty_req), &info, reason));
    const char hidden[] = "requires=native\0,unavailable_device\n";
    assert(!sdk_compat_check(hidden, sizeof(hidden) - 1, &info, reason));
    assert(!sdk_abi_parse("sdk_version=1\n", 14, &info));
    assert(!sdk_abi_parse("sdk_version=0\nsyscall_abi=1\narch=aarch64\nfeatures=native\n", 55, &info));
}

static void check_security_formats(void)
{
    const char short_path[3] = {'/', 'x', '.'};
    assert(!package_discovery_path_valid(short_path, sizeof(short_path)));
    unsigned char sandbox[PACKAGE_SANDBOX_BYTES] = {0};
    memcpy(sandbox, PACKAGE_SANDBOX_MAGIC, 8);
    sandbox[8] = 3;
    memcpy(sandbox + 12, "/data/home/test", 15);
    sandbox[108] = 10;
    sandbox[111] = 2;
    sandbox[112] = 80;
    assert(package_sandbox_valid(sandbox, sizeof(sandbox)));
    sandbox[114] = 2;
    assert(!package_sandbox_valid(sandbox, sizeof(sandbox)));
    sandbox[114] = 0;
    sandbox[8] = 16;
    assert(!package_sandbox_valid(sandbox, sizeof(sandbox)));
    unsigned char fresh[PACKAGE_FRESH_BYTES] = {0};
    memcpy(fresh, PACKAGE_FRESH_MAGIC, 8);
    fresh[8] = PACKAGE_ARCH_AARCH64;
    fresh[16] = 1;
    fresh[24] = 100;
    fresh[32] = 200;
    fresh[40] = 160;
    assert(package_fresh_valid(fresh, sizeof(fresh), PACKAGE_ARCH_AARCH64, 100));
    assert(!package_fresh_valid(fresh, sizeof(fresh), PACKAGE_ARCH_AARCH64, 99));
    assert(!package_fresh_valid(fresh, sizeof(fresh), PACKAGE_ARCH_AARCH64, 200));
    assert(!package_fresh_valid(fresh, sizeof(fresh), PACKAGE_ARCH_RISCV64, 150));
    fresh[44] = 1;
    assert(!package_fresh_valid(fresh, sizeof(fresh), PACKAGE_ARCH_AARCH64, 150));
}

int main(void)
{
    check_arch_helpers();
    check_paths();
    check_discovery_select();
    check_rotation_and_release();
    check_sdk_caps();
    check_security_formats();
    puts("PASS: multi-arch package format, discovery selection, signer rotation and release validation verified.");
    return 0;
}
