#include "security_audit.h"
#include "console.h"
#include "cpu.h"
#include "crypto.h"
#include "irq.h"
#include "smp_lock.h"
#include "vfs.h"
#include <string.h>

enum { QUEUE = 64, BATCH = QUEUE + 1, SCAN_BATCH = 16 };
static const char path[] = "/data/.audit";
static struct smp_lock lock;
static struct uos_audit_record events[QUEUE];
static unsigned head, used, state;
static uint64_t records, next_attempt, lost_seen[SMP_LOCK_SLOTS];
static uint64_t lost[SMP_LOCK_SLOTS];
static unsigned char tip[32];
_Static_assert(sizeof(struct uos_audit_record) == 80, "audit record encoding");

static void lost_one(unsigned cpu)
{
    uint64_t count = __atomic_load_n(&lost[cpu], __ATOMIC_RELAXED);
    if (count != UINT64_MAX) { __atomic_store_n(&lost[cpu], count + 1, __ATOMIC_RELAXED); }
}

void audit_record(unsigned kind, uint64_t pid, uint32_t uid, uint64_t argument)
{
    unsigned cpu = smp_current_slot();
    if (cpu >= SMP_LOCK_SLOTS) { return; }
    uint64_t flags = irq_save(), now = timer_ticks(), hz = timer_frequency();
    if (!smp_lock_acquire(&lock, cpu, now, hz / 10 + 1)) {
        lost_one(cpu);
        irq_restore(flags);
        return;
    }
    struct uos_audit_record *last = &events[(head + used + QUEUE - 1) % QUEUE];
    if (used && kind == UOS_AUDIT_FIREWALL && last->kind == kind && last->argument == argument && last->pid == pid &&
        last->uid == uid && now - last->ticks < hz && last->count < UINT64_MAX) {
        ++last->count;
    } else if (used < QUEUE) {
        events[(head + used++) % QUEUE] = (struct uos_audit_record){
            .ticks = now, .pid = pid, .uid = uid, .kind = kind, .count = 1, .argument = argument};
    } else {
        lost_one(cpu);
    }
    smp_lock_release(&lock, cpu);
    irq_restore(flags);
}

static void chain(const unsigned char previous[32], const struct uos_audit_record *record, unsigned char out[32])
{
    static const char domain[] = "OurOS audit record v1";
    struct sha256 h;
    sha256_init(&h);
    sha256_update(&h, domain, sizeof(domain) - 1);
    sha256_update(&h, previous, 32);
    sha256_update(&h, record, offsetof(struct uos_audit_record, chain));
    sha256_final(&h, out);
}

static bool read_record(uint64_t index, struct uos_audit_record *record)
{
    if (!index || index > UINT32_MAX / sizeof(*record)) { return false; }
    size_t got;
    return vfs_read_audit((uint32_t)((index - 1) * sizeof(*record)), record, sizeof(*record), &got) == FS_OK &&
        got == sizeof(*record);
}

static unsigned scan(unsigned char digest[32], uint64_t *count)
{
    struct fs_metadata metadata;
    enum fs_result result = vfs_audit_metadata(&metadata);
    if (result != FS_OK && result != FS_NOT_FOUND) { return UOS_AUDIT_MEDIA_ERROR; }
    if (result == FS_OK &&
        (metadata.links != 1 || metadata.bytes % sizeof(struct uos_audit_record) ||
         (metadata.mode & 0170000) != 0100000 || metadata.bytes > UINT32_MAX)) {
        return UOS_AUDIT_INVALID;
    }
    *count = result == FS_OK ? metadata.bytes / sizeof(struct uos_audit_record) : 0;
    memset(digest, 0, 32);
    struct uos_audit_record batch[SCAN_BATCH];
    for (uint64_t first = 0; first < *count;) {
        size_t n = *count - first < SCAN_BATCH ? (size_t)(*count - first) : SCAN_BATCH;
        size_t got, bytes = n * sizeof(*batch);
        if (vfs_read_audit((uint32_t)(first * sizeof(*batch)), batch, bytes, &got) != FS_OK || got != bytes) {
            return UOS_AUDIT_MEDIA_ERROR;
        }
        for (size_t i = 0; i < n; ++i) {
            const struct uos_audit_record *record = &batch[i];
            if (record->sequence != first + i + 1 || !record->count || record->kind < UOS_AUDIT_LOGIN ||
                record->kind > UOS_AUDIT_ACCOUNT) {
                return UOS_AUDIT_INVALID;
            }
            chain(digest, record, digest);
            if (!crypto_equal(digest, record->chain, 32)) { return UOS_AUDIT_INVALID; }
        }
        first += n;
    }
    return UOS_AUDIT_ACTIVE;
}

/* Filesystem access stays on the boot CPU. Producers run with IRQs masked,
 * and never block on the filesystem or the hashing of a batch. */
static bool commit(void)
{
    if (!vfs_audit_writable()) { return false; }
    if (state == UOS_AUDIT_WAITING) { state = scan(tip, &records); }
    if (state != UOS_AUDIT_ACTIVE) { return false; }
    static struct uos_audit_record batch[BATCH];
    uint64_t new_lost[SMP_LOCK_SLOTS], dropped = 0;
    uint64_t flags = irq_save(), now = timer_ticks();
    if (!smp_lock_acquire(&lock, SMP_LOCK_BOOT, now, timer_frequency() / 10 + 1)) {
        irq_restore(flags);
        return false;
    }
    unsigned from_queue = used, n = from_queue;
    for (unsigned i = 0; i < SMP_LOCK_SLOTS; ++i) {
        new_lost[i] = __atomic_load_n(&lost[i], __ATOMIC_RELAXED);
        uint64_t delta = new_lost[i] - lost_seen[i];
        dropped = delta > UINT64_MAX - dropped ? UINT64_MAX : dropped + delta;
    }
    if (dropped) { batch[n++] = (struct uos_audit_record){.ticks = now, .kind = UOS_AUDIT_LOST, .count = dropped}; }
    for (unsigned i = 0; i < from_queue; ++i) { batch[i] = events[(head + i) % QUEUE]; }
    /* Drop records only after making a private copy; on media error the log
     * stops and reports failure instead of silently reusing sequence IDs. */
    head = (head + from_queue) % QUEUE;
    used -= from_queue;
    smp_lock_release(&lock, SMP_LOCK_BOOT);
    irq_restore(flags);
    if (!n) { return true; }
    uint64_t old = records * sizeof(*batch), end = old + n * sizeof(*batch);
    if (end > vfs_write_limit(path)) {
        state = UOS_AUDIT_FULL;
        return false;
    }
    unsigned char digest[32];
    memcpy(digest, tip, sizeof(digest));
    for (unsigned i = 0; i < n; ++i) {
        batch[i].sequence = records + i + 1;
        chain(digest, &batch[i], batch[i].chain);
        memcpy(digest, batch[i].chain, sizeof(digest));
    }
    enum fs_result result = vfs_append_audit((uint32_t)old, batch, n * sizeof(*batch));
    if (result != FS_OK) {
        state = UOS_AUDIT_MEDIA_ERROR;
        return false;
    }
    if (dropped) { memcpy(lost_seen, new_lost, sizeof(lost_seen)); }
    records += n;
    memcpy(tip, digest, sizeof(tip));
    return true;
}

static unsigned pending(void)
{
    uint64_t flags = irq_save();
    if (!smp_lock_acquire(&lock, SMP_LOCK_BOOT, timer_ticks(), timer_frequency() / 10 + 1)) {
        irq_restore(flags);
        return QUEUE;
    }
    unsigned n = used;
    for (unsigned i = 0; i < SMP_LOCK_SLOTS; ++i) { n += __atomic_load_n(&lost[i], __ATOMIC_RELAXED) != lost_seen[i]; }
    smp_lock_release(&lock, SMP_LOCK_BOOT);
    irq_restore(flags);
    return n;
}

void audit_service(void)
{
    if (state >= UOS_AUDIT_INVALID || !vfs_data_mounted()) { return; }
    uint64_t now = timer_ticks();
    if (now < next_attempt) { return; }
    next_attempt = now + timer_frequency();
    if (pending()) { (void)commit(); }
}

void audit_status(struct uos_audit_status *out)
{
    if (state == UOS_AUDIT_WAITING && vfs_data_mounted()) { state = scan(tip, &records); }
    *out = (struct uos_audit_status){
        .records = records, .pending = pending(), .counter_hz = timer_frequency(), .version = 1, .state = state};
    memcpy(out->tip, tip, 32);
    for (unsigned i = 0; i < SMP_LOCK_SLOTS; ++i) {
        uint64_t count = __atomic_load_n(&lost[i], __ATOMIC_RELAXED);
        out->lost = count > UINT64_MAX - out->lost ? UINT64_MAX : out->lost + count;
    }
}

bool audit_verify(const unsigned char *expected)
{
    unsigned char digest[32];
    uint64_t count;
    return vfs_data_mounted() && scan(digest, &count) == UOS_AUDIT_ACTIVE &&
        (!expected || crypto_equal(expected, digest, 32));
}

bool audit_read(uint64_t sequence, struct uos_audit_record *out)
{ return vfs_data_mounted() && sequence <= records && read_record(sequence, out); }

bool audit_flush(void)
{
    if (!vfs_data_mounted()) { return !pending(); }
    for (unsigned i = 0; i < (QUEUE + BATCH - 1) / BATCH + 2; ++i) {
        if (!pending()) { return state < UOS_AUDIT_INVALID; }
        if (!commit()) { return false; }
    }
    return !pending();
}

bool audit_command(const char *line)
{
    const char *name = "auditinfo";
    while (*name && *name == *line) {
        ++name;
        ++line;
    }
    if (*name || *line) { return false; }
    struct uos_audit_status s;
    audit_status(&s);
    console_write("Audit records=");
    console_u64(s.records);
    console_write(" pending=");
    console_u64(s.pending);
    console_write(" lost=");
    console_u64(s.lost);
    console_write(" state=");
    console_u64(s.state);
    console_write("\n");
    return true;
}
