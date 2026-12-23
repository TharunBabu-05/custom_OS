#include "attest.h"
#include "console.h"
#include "crypto.h"
#include "dt_resources.h"
#include "vfs.h"
#include <string.h>

enum { EVENTS = 64 };
static struct uos_measurement log_entries[EVENTS];
static unsigned char boot_digest[32], base[32], tip[32];
static uint64_t total;
static bool require_signature;
static bool boot_frozen;
extern const unsigned char __text_start[], __text_end[], __rodata_end[], __data_start[], __data_end[];

static void digest(const void *bytes, size_t size, unsigned char out[32])
{
    struct sha256 hash;
    sha256_init(&hash);
    sha256_update(&hash, bytes, size);
    sha256_final(&hash, out);
}

static void extend(unsigned kind, unsigned flags, const char *label, const unsigned char d[32])
{
    static const char tag[] = "OurOS measurement v1";
    struct uos_measurement *entry = &log_entries[total % EVENTS];
    if (total >= EVENTS) { memcpy(base, entry->chain, sizeof(base)); }
    *entry = (struct uos_measurement){.sequence = ++total, .kind = kind, .flags = flags};
    for (unsigned i = 0; i + 1 < sizeof(entry->label) && label[i]; ++i) { entry->label[i] = label[i]; }
    memcpy(entry->digest, d, 32);
    struct sha256 hash;
    sha256_init(&hash);
    sha256_update(&hash, tag, sizeof(tag) - 1);
    sha256_update(&hash, tip, sizeof(tip));
    sha256_update(&hash, entry, offsetof(struct uos_measurement, chain));
    sha256_final(&hash, entry->chain);
    memcpy(tip, entry->chain, sizeof(tip));
}

static void measure(unsigned kind, const char *name, const void *p, size_t bytes)
{
    unsigned char hash[32];
    digest(p, bytes, hash);
    extend(kind, 0, name, hash);
}

void attest_boot(uintptr_t dtb, bool enforcing)
{
    require_signature = enforcing;
    measure(UOS_MEASURE_TEXT, "kernel.text", __text_start, (uintptr_t)__text_end - (uintptr_t)__text_start);
    measure(UOS_MEASURE_RODATA, "kernel.rodata", __text_end, (uintptr_t)__rodata_end - (uintptr_t)__text_end);
    measure(UOS_MEASURE_DATA, "kernel.data.init", __data_start, (uintptr_t)__data_end - (uintptr_t)__data_start);
    const unsigned char *args;
    uint32_t length;
    if (dtb) {
        const unsigned char *header = (const void *)dtb;
        uint32_t size = dt_cell(header + 4);
        if (dt_cell(header) == 0xd00dfeed && size >= 40 && size <= 0x200000) {
            measure(UOS_MEASURE_DTB, "firmware.dtb", header, size);
            if (dt_property(header, size, "/chosen", "bootargs", &args, &length)) {
                measure(UOS_MEASURE_BOOTARGS, "firmware.bootargs", args, length);
            }
        }
    }
    unsigned char policy[2] = {require_signature, (unsigned char)exec_key_count()};
    measure(UOS_MEASURE_EXEC_POLICY, "kernel.exec_policy", policy, sizeof(policy));
    memcpy(boot_digest, tip, sizeof(tip));
}

void attest_boot_config(void)
{
    if (boot_frozen || !vfs_boot_mounted()) { return; }
    boot_frozen = true;
    const char *const files[] = {"/boot/CONFIG.TXT", "/boot/CMDLINE.TXT"};
    for (unsigned i = 0; i < sizeof(files) / sizeof(*files); ++i) {
        unsigned char buffer[512], hash[32];
        uint32_t bytes;
        if (vfs_file_size(files[i], &bytes) != FS_OK) { continue; }
        struct sha256 sum;
        sha256_init(&sum);
        bool ok = true;
        for (uint32_t at = 0; at < bytes;) {
            size_t got;
            if (vfs_read(files[i], at, buffer, sizeof(buffer), &got) != FS_OK || !got || got > bytes - at) {
                ok = false;
                break;
            }
            sha256_update(&sum, buffer, got);
            at += (uint32_t)got;
        }
        if (ok) {
            sha256_final(&sum, hash);
            extend(UOS_MEASURE_BOOT_CONFIG, 0, files[i], hash);
        }
    }
    memcpy(boot_digest, tip, sizeof(tip));
}

void attest_elf(const char *label, const unsigned char hash[32], bool signed_image)
{
    boot_frozen = true;
    extend(UOS_MEASURE_ELF, signed_image ? UOS_MEASURE_SIGNED : 0, label, hash);
}

bool exec_signature_required(void) { return require_signature; }

void attest_quote(const unsigned char nonce[32], struct uos_attestation *out)
{
    static const char tag[] = "OurOS software quote v1";
    *out = (struct uos_attestation){
        .first = total > EVENTS ? total - EVENTS + 1 : 1,
        .count = total,
        .version = 1,
        .flags = require_signature ? UOS_ATTEST_ENFORCING : 0};
    memcpy(out->boot, boot_digest, 32);
    memcpy(out->base, base, 32);
    memcpy(out->tip, tip, 32);
    struct sha256 hash;
    sha256_init(&hash);
    sha256_update(&hash, tag, sizeof(tag) - 1);
    sha256_update(&hash, nonce, 32);
    sha256_update(&hash, out, offsetof(struct uos_attestation, binding));
    sha256_final(&hash, out->binding);
}

bool attest_event(uint64_t sequence, struct uos_measurement *out)
{
    if (!sequence || sequence > total || total - sequence >= EVENTS) { return false; }
    *out = log_entries[(sequence - 1) % EVENTS];
    return true;
}

bool attest_command(const char *line)
{
    static const char command[] = "attestinfo";
    unsigned i = 0;
    while (command[i] && command[i] == line[i]) { ++i; }
    if (command[i] != line[i]) { return false; }
    console_write("Measured boot events=");
    console_u64(total);
    console_write(" enforce_signatures=");
    console_u64(require_signature);
    console_write(" pinned_keys=");
    console_u64(exec_key_count());
    console_write("\n");
    return true;
}
