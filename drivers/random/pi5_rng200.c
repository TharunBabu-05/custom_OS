#include "rng200.h"
#include "dt_property.h"
#include "crypto.h"
#include "console.h"
#include "cpu.h"
#ifdef OUROS_PI5
#include "smp_lock.h"
static struct smp_lock rng_lock;
static struct rng200_state source;
static uintptr_t base;
static bool tested;
static bool test_pass;
static unsigned rng_slot(void)
{
    unsigned slot = smp_current_slot();
    return slot < SMP_LOCK_SLOTS ? slot : SMP_LOCK_BOOT;
}
#endif
static uint32_t be32(const unsigned char *p)
{ return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static uint64_t entropy_requests, entropy_bytes, entropy_failures;
static enum block_result entropy_last = BLOCK_NOT_READY;
static enum block_result entropy_result(enum block_result result, size_t n)
{
    __atomic_fetch_add(&entropy_requests, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&entropy_last, result, __ATOMIC_RELEASE);
    if (result == BLOCK_OK) {
        __atomic_fetch_add(&entropy_bytes, n, __ATOMIC_RELAXED);
    } else {
        __atomic_fetch_add(&entropy_failures, 1, __ATOMIC_RELAXED);
    }
    return result;
}
struct platform_entropy_health platform_rng_health(void)
{
    return (struct platform_entropy_health){
        __atomic_load_n(&entropy_requests, __ATOMIC_RELAXED), __atomic_load_n(&entropy_bytes, __ATOMIC_RELAXED),
        __atomic_load_n(&entropy_failures, __ATOMIC_RELAXED), __atomic_load_n(&entropy_last, __ATOMIC_ACQUIRE)};
}
static bool bytes(const unsigned char *p, uint32_t n, const char *s)
{
    uint32_t i = 0;
    while (s[i]) {
        if (i >= n || p[i] != (unsigned char)s[i]) { return false; }
        ++i;
    }
    return i < n && !p[i];
}
bool pi5_rng200_description(const void *dt, size_t available, uint64_t *address)
{
    const char *soc = "/soc@107c000000", *rng = "/soc@107c000000/rng@7d208000";
    const unsigned char *p;
    uint32_t n;
    if (!address || !dt_property(dt, available, "/", "compatible", &p, &n)) { return false; }
    bool board = false;
    for (uint32_t at = 0; at < n;) {
        if (bytes(p + at, n - at, "brcm,bcm2712")) { board = true; }
        while (at < n && p[at]) { ++at; }
        ++at;
    }
    if (!board) { return false; }
    const char *paths[] = {"/", "/", soc, soc};
    const char *keys[] = {"#address-cells", "#size-cells", "#address-cells", "#size-cells"};
    for (unsigned i = 0; i < 4; ++i) {
        if (!dt_property(dt, available, paths[i], keys[i], &p, &n) || n != 4 || be32(p) != (i < 2 ? 2u : 1u)) {
            return false;
        }
    }
    if (!dt_property(dt, available, soc, "ranges", &p, &n) || n != 16 || be32(p) != 0 || be32(p + 4) != 16 ||
        be32(p + 8) != 0 || be32(p + 12) != 0x80000000) {
        return false;
    }
    if (!dt_property(dt, available, rng, "compatible", &p, &n) || !bytes(p, n, "brcm,bcm2711-rng200")) { return false; }
    if (!dt_property(dt, available, rng, "status", &p, &n) || !bytes(p, n, "okay")) { return false; }
    if (!dt_property(dt, available, rng, "reg", &p, &n) || n != 8 || be32(p) != 0x7d208000 || be32(p + 4) != 0x28) {
        return false;
    }
    *address = 0x107d208000ULL;
    return true;
}
#ifdef OUROS_PI5
static bool read_reg(void *ctx, unsigned at, uint32_t *v)
{
    (void)ctx;
    if ((at & 3) || at >= 0x28) { return false; }
    *v = *(volatile uint32_t *)(base + at);
    __asm__ volatile("dmb sy" ::: "memory");
    return true;
}
static bool write_reg(void *ctx, unsigned at, uint32_t v)
{
    (void)ctx;
    if (!((at == 0x10 && v == 0x40000) || (at == 0x24 && v == 512) || at == 0)) { return false; }
    __asm__ volatile("dmb sy" ::: "memory");
    *(volatile uint32_t *)(base + at) = v;
    __asm__ volatile("dsb sy" ::: "memory");
    return true;
}
static uint64_t ticks(void *ctx)
{
    (void)ctx;
    return timer_ticks();
}
enum block_result platform_random_bytes(void *out, size_t n)
{
    uint64_t hz = timer_frequency();
    if (!hz || hz > 10000000000ULL) { return entropy_result(BLOCK_NOT_READY, n); }
    unsigned slot = rng_slot();
    if (!smp_lock_acquire(&rng_lock, slot, timer_ticks(), hz / 5 + 1)) { return entropy_result(BLOCK_TIMEOUT, n); }
    enum block_result r = (tested && test_pass && source.ready) ? rng200_bytes(&source, out, n) : BLOCK_NOT_READY;
    smp_lock_release(&rng_lock, slot);
    return entropy_result(r, n);
}
bool platform_rng_prepare(uintptr_t dtb)
{
    uint64_t hz = timer_frequency();
    if (!hz || hz > 10000000000ULL) { return false; }
    unsigned slot = rng_slot();
    if (!smp_lock_acquire(&rng_lock, slot, timer_ticks(), hz / 5 + 1)) { return false; }
    if (!tested) {
        uint64_t address;
        if (!pi5_rng200_description((const void *)dtb, 0x200000, &address)) {
            smp_lock_release(&rng_lock, slot);
            return false;
        }
        base = (uintptr_t)address;
        tested = true;
        struct rng200_io io = {NULL, read_reg, write_reg, ticks, hz};
        enum block_result r = rng200_init(&io, &source);
        unsigned char first[64] = {0}, second[64] = {0};
        if (r == BLOCK_OK) { r = rng200_bytes(&source, first, sizeof(first)); }
        if (r == BLOCK_OK) { r = rng200_bytes(&source, second, sizeof(second)); }
        if (r == BLOCK_OK && crypto_equal(first, second, sizeof(first))) {
            source.ready = false;
            source.error = BLOCK_IO;
        }
        test_pass = r == BLOCK_OK && source.ready;
        crypto_wipe(first, sizeof(first));
        crypto_wipe(second, sizeof(second));
    }
    bool ok = test_pass && source.ready;
    smp_lock_release(&rng_lock, slot);
    return ok;
}
void platform_rng_test(uintptr_t dtb)
{
    uint64_t hz = timer_frequency();
    if (!hz || hz > 10000000000ULL) {
        console_write("RNG200: invalid timer frequency.\n");
        return;
    }
    unsigned slot = rng_slot();
    bool was_tested = false;
    if (smp_lock_acquire(&rng_lock, slot, timer_ticks(), hz / 5 + 1)) {
        was_tested = tested;
        smp_lock_release(&rng_lock, slot);
    } else {
        console_write("RNG200: lock busy.\n");
        return;
    }
    if (was_tested) {
        console_write("RNG self-test already attempted; cached status only.\n");
    } else if (!platform_rng_prepare(dtb)) {
        if (!smp_lock_acquire(&rng_lock, slot, timer_ticks(), hz / 5 + 1)) {
            console_write("RNG200: lock busy.\n");
            return;
        }
        bool now_tested = tested;
        smp_lock_release(&rng_lock, slot);
        if (!now_tested) {
            console_write("RNG200: unsupported DT mapping; no MMIO touched.\n");
            return;
        }
    }
    if (!smp_lock_acquire(&rng_lock, slot, timer_ticks(), hz / 5 + 1)) {
        console_write("RNG200: lock busy.\n");
        return;
    }
    struct rng200_state snap = source;
    uintptr_t snap_base = base;
    bool snap_pass = test_pass;
    smp_lock_release(&rng_lock, slot);
    console_write("RNG200: ");
    console_write(block_error(snap.error));
    console_write(" phase=");
    console_u64(snap.phase);
    console_write(" base=");
    console_hex(snap_base);
    console_write(snap.inherited ? " configuration=inherited\n" : " configuration=initialized\n");
    console_write("control=");
    console_hex(snap.control);
    console_write(" status=");
    console_hex(snap.status);
    console_write(" warmup_bits=");
    console_u64(snap.total_bits);
    console_write(" discarded_words=");
    console_u64(snap.discarded);
    console_write(" consumed_words=");
    console_u64(snap.words);
    console_write(" conditioned_blocks=");
    console_u64(snap.blocks);
    console_write("\n");
    console_write(
        snap_pass ? "PASS: hardware source supplied two distinct 64-byte conditioned samples; sample bytes erased.\n"
                  : "RNG test failed; randomness unavailable. Reboot before retry.\n");
    console_write(
        "No random bytes printed. Engineering health checks are not entropy certification; RNG testing alone does not authenticate Wi-Fi.\n");
}
#elif defined(OUROS_VIRTIO_RNG)
#include "virtio_rng.h"
bool platform_rng_prepare(uintptr_t dtb)
{
    (void)dtb;
    return virtio_rng_ready();
}
enum block_result platform_random_bytes(void *out, size_t n) { return entropy_result(virtio_rng_read(out, n), n); }
void platform_rng_test(uintptr_t dtb)
{
    (void)dtb;
    unsigned char sample[32];
    console_write(
        virtio_rng_read(sample, sizeof(sample)) == BLOCK_OK ? "PASS: virtio-rng supplied an entropy sample.\n"
                                                            : "virtio-rng unavailable.\n");
    crypto_wipe(sample, sizeof(sample));
}
#else
bool platform_rng_prepare(uintptr_t dtb)
{
    (void)dtb;
    return false;
}
enum block_result platform_random_bytes(void *out, size_t n)
{
    if (out && n <= 256) { crypto_wipe(out, n); }
    return entropy_result(BLOCK_NOT_READY, n);
}
void platform_rng_test(uintptr_t dtb)
{
    (void)dtb;
    console_write("No platform RNG available.\n");
}
#endif
