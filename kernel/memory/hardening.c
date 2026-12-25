#include "hardening.h"
#include "console.h"
#include "cpu.h"
#include "dt_property.h"
#include "irq.h"
#include "mmu.h"
#include "heap.h"
#include "rng200.h"
#include "smp.h"
#include "smp_lock.h"
#include "pac.h"
#include <string.h>

uint64_t __stack_chk_guard;
uint64_t boot_stack_guard;
uint64_t worker_stack_guards[SMP_WORKER_LIMIT];
/* Page-aligned objects only have an accessible prefix. Its length encodes all
 * shadow bytes for the page, including the final partial 8-byte granule. */
static uint16_t shadow[MMU_HEAP_SIZE / PAGE_SIZE];
static uint64_t seed;
/* The RNG driver is not running at boot, so early guards come from the seed.
 * Without the firmware's /chosen/rng-seed that seed is only the timer and an
 * address, which an attacker can guess. Count such guards so boot can say so. */
static bool firmware_seeded;
static unsigned weak_guards;

uint64_t hardening_guard(void)
{
    uint64_t sample;
    if (platform_random_bytes(&sample, sizeof(sample)) != BLOCK_OK) {
        uint64_t flags = irq_save();
        sample = seed += 0x9e3779b97f4a7c15ULL;
        sample ^= timer_ticks();
        if (!firmware_seeded) { ++weak_guards; }
        irq_restore(flags);
    }
    sample = (sample ^ (sample >> 30)) * 0xbf58476d1ce4e5b9ULL;
    sample = (sample ^ (sample >> 27)) * 0x94d049bb133111ebULL;
    sample = (sample ^ (sample >> 31)) & ~255ULL;
    return sample ? sample : 0x100;
}

/* FEAT_RNG: ID_AA64ISAR0_EL1.RNDR (bits 63:60) reports RNDR, which clears
 * PSTATE.Z on success. */
static bool cpu_random64(uint64_t *value)
{
#if defined(__aarch64__) && !defined(OUROS_ARCH_STUB) && !__STDC_HOSTED__
    uint64_t isar0;
    __asm__ volatile("mrs %0, id_aa64isar0_el1" : "=r"(isar0));
    if (!(isar0 >> 60)) { return false; }
    uint64_t ok;
    __asm__ volatile("mrs %0, s3_3_c2_c4_0\n\tcset %1, ne" : "=r"(*value), "=r"(ok)::"cc");
    return ok;
#else
    (void)value;
    return false;
#endif
}

uint64_t hardening_kaslr_entropy(const char **source)
{
    uint64_t sample;
    if (cpu_random64(&sample)) {
        *source = "rndr";
    } else {
        uint64_t flags = irq_save();
        sample = seed += 0x9e3779b97f4a7c15ULL;
        sample ^= timer_ticks();
        irq_restore(flags);
        *source = firmware_seeded ? "rng-seed" : "timer";
    }
    sample = (sample ^ (sample >> 30)) * 0xbf58476d1ce4e5b9ULL;
    sample = (sample ^ (sample >> 27)) * 0x94d049bb133111ebULL;
    return sample ^ (sample >> 31);
}

void hardening_bootstrap(uintptr_t dtb)
{
    seed = timer_ticks() ^ (uintptr_t)&seed;
    const unsigned char *entropy;
    uint32_t bytes;
    if (dtb && dt_property((const void *)dtb, 0x200000, "/chosen", "rng-seed", &entropy, &bytes) && bytes >= 8) {
        uint64_t random;
        memcpy(&random, entropy, sizeof(random));
        seed ^= random;
        firmware_seeded = random != 0;
    }
    __stack_chk_guard = hardening_guard();
    boot_stack_guard = hardening_guard();
    for (unsigned i = 0; i < SMP_WORKER_LIMIT; ++i) { worker_stack_guards[i] = hardening_guard(); }
}

unsigned hardening_weak_guards(void)
{
    uint64_t flags = irq_save();
    unsigned count = weak_guards;
    irq_restore(flags);
    return count;
}

static void failure_at(const char *message, uintptr_t address, uintptr_t pc) __attribute__((noreturn));
static void failure_at(const char *message, uintptr_t address, uintptr_t pc)
{
    irq_fatal_stop();
    console_write(message);
    console_hex(address);
    if (pc) {
        console_write(" pc=");
        console_hex(pc);
    }
    console_write("\n");
    cpu_halt();
    for (;;) {}
}

static void failure(const char *message, uintptr_t address) __attribute__((noreturn));
static void failure(const char *message, uintptr_t address) { failure_at(message, address, 0); }

void __stack_chk_fail(void);
void __stack_chk_fail(void)
{ failure("FATAL: kernel stack canary changed at ", (uintptr_t)__builtin_return_address(0)); }

void hardening_shadow(uintptr_t base, unsigned pages, size_t accessible)
{
    size_t index = (base - MMU_HEAP_BASE) / PAGE_SIZE;
    for (unsigned i = 0; i < pages; ++i) {
        unsigned valid = accessible < PAGE_SIZE ? (unsigned)accessible : PAGE_SIZE;
        __atomic_store_n(&shadow[index + i], (uint16_t)valid, __ATOMIC_RELEASE);
        accessible -= valid;
    }
}

#ifdef OUROS_KASAN_FULL
static void heap_report(uintptr_t address, size_t bytes, bool write, uintptr_t pc, size_t index);
static void flat_check(uintptr_t address, size_t bytes, bool write, uintptr_t pc);
#endif

/* pc is the instrumented access that called the ASAN hook, for the report. */
static void check_at(const void *p, size_t bytes, bool write, uintptr_t pc)
{
    uintptr_t address = (uintptr_t)p;
    if (!bytes) { return; }
    if (address < MMU_HEAP_BASE || address - MMU_HEAP_BASE >= MMU_HEAP_SIZE) {
#ifdef OUROS_KASAN_FULL
        flat_check(address, bytes, write, pc);
#endif
        return;
    }
    while (bytes) {
        size_t index = (address - MMU_HEAP_BASE) / PAGE_SIZE, offset = address % PAGE_SIZE;
        size_t count = PAGE_SIZE - offset;
        if (count > bytes) { count = bytes; }
        if (index >= MMU_HEAP_SIZE / PAGE_SIZE || offset + count > __atomic_load_n(&shadow[index], __ATOMIC_ACQUIRE)) {
#ifdef OUROS_KASAN_FULL
            heap_report(address, bytes, write, pc, index);
#endif
            failure_at(write ? "KASAN-lite: poisoned write at " : "KASAN-lite: poisoned read at ", address, pc);
        }
        address += count;
        bytes -= count;
    }
}

void hardening_check(const void *p, size_t bytes, bool write)
{ check_at(p, bytes, write, (uintptr_t)__builtin_return_address(0)); }

#define ASAN_CALLBACKS(size) \
    void __asan_load##size##_noabort(uintptr_t p) \
    { check_at((void *)p, size, false, (uintptr_t)__builtin_return_address(0)); } \
    void __asan_store##size##_noabort(uintptr_t p) \
    { check_at((void *)p, size, true, (uintptr_t)__builtin_return_address(0)); }
ASAN_CALLBACKS(1)
ASAN_CALLBACKS(2)
ASAN_CALLBACKS(4)
ASAN_CALLBACKS(8)
ASAN_CALLBACKS(16)
void __asan_loadN_noabort(uintptr_t p, size_t bytes)
{ check_at((void *)p, bytes, false, (uintptr_t)__builtin_return_address(0)); }
void __asan_storeN_noabort(uintptr_t p, size_t bytes)
{ check_at((void *)p, bytes, true, (uintptr_t)__builtin_return_address(0)); }
void __asan_handle_no_return(void);
/* A noreturn call abandons the frames below it. Contained probes clear the
 * stack shadow they leave themselves; a halting path needs nothing. */
void __asan_handle_no_return(void) {}

#ifdef OUROS_KASAN_FULL
/* Whole-kernel shadow (task 565). Shadow bytes follow the ASan encoding: 0
 * is 8 accessible bytes, 1-7 a partial granule, and the compiler's stack
 * values F1-F3 (redzones), F5 (a returned fake frame) and F8 (out of scope).
 * F9 marks a global redzone and FB a freed page. */
enum {
    SHADOW_GLOBAL = 0xf9,
    SHADOW_PAGE_FREE = 0xfb,
    SHADOW_ALLOCA_LEFT = 0xca,
    SHADOW_ALLOCA_RIGHT = 0xcb,
    TRACE = 4,
    HEAP_TRACKS = 8192,
    GLOBAL_TABLES = 1024,
    FAKE_CLASSES = 8,
    FRAME_MAGIC = 0x41b58ab3,
    FRAME_RETIRED = 0x45e0360e
};
struct asan_global {
    uintptr_t begin;
    size_t size, size_with_redzone;
    const char *name, *module;
    uintptr_t dynamic_init, location, odr_indicator;
};
struct page_track {
    uint32_t alloc[TRACE], free[TRACE];
};
struct heap_track {
    uint32_t page, freed, bytes, reserved;
    uint32_t alloc[TRACE], free[TRACE];
};
/* Fake frames for use-after-return detection, per CPU and size class
 * (64 << class bytes). A returned frame stays poisoned until its slot is
 * reused, round robin, so a stale pointer into it is reported. */
static const unsigned fake_slots[FAKE_CLASSES] = {64, 64, 32, 32, 16, 8, 4, 2};
struct fake_stack {
    uintptr_t base[FAKE_CLASSES];
    unsigned next[FAKE_CLASSES];
    /* The compiler-rt protocol: a frame's last word points at its slot's
     * flag, which the compiled epilogue clears on return. */
    unsigned char flags[FAKE_CLASSES][64];
};
extern const unsigned char __text_start[], __stack_bottom[], __stack_top[];
typedef void (*kasan_constructor)(void);
extern kasan_constructor __init_array_start[], __init_array_end[];
int __asan_option_detect_stack_use_after_return;
static uint64_t kasan_ram;
static struct page_track *page_tracks;
static struct heap_track *heap_tracks;
static struct fake_stack fakes[SMP_LOCK_SLOTS];
static const struct asan_global *global_tables[GLOBAL_TABLES];
static size_t global_counts[GLOBAL_TABLES];
static unsigned global_table_count;
static uint64_t globals_registered;
/* A contained probe (kasantest): the report jumps back to its driver. */
static void *probe_jump[5];
static volatile bool probe_armed;
static const char *probe_kind;
static uintptr_t probe_sp;
static bool equal(const char *a, const char *b);

static unsigned char *shadow_of(uintptr_t address)
{ return (unsigned char *)(uintptr_t)(KASAN_SHADOW_OFFSET + (address >> 3)); }
static bool covered(uintptr_t address) { return address >= KASAN_RAM_BASE && address - KASAN_RAM_BASE < kasan_ram; }
static uint64_t align_up(uint64_t value, uint64_t to) { return (value + to - 1) & ~(to - 1); }
static uint64_t fake_bytes(void)
{
    uint64_t bytes = 0;
    for (unsigned c = 0; c < FAKE_CLASSES; ++c) { bytes += (uint64_t)fake_slots[c] << (6 + c); }
    return bytes;
}

uint64_t hardening_kasan_bytes(uint64_t ram_bytes)
{
    uint64_t shadow_bytes = align_up(ram_bytes / 8, PAGE_SIZE);
    uint64_t tracks = align_up(ram_bytes / PAGE_SIZE * sizeof(struct page_track), PAGE_SIZE);
    uint64_t heap = align_up(HEAP_TRACKS * sizeof(struct heap_track), PAGE_SIZE);
    return align_up(shadow_bytes + tracks + heap + SMP_LOCK_SLOTS * fake_bytes(), 2ULL << 20);
}

static void poison(uintptr_t begin, uintptr_t end, unsigned char value)
{
    for (uintptr_t a = begin & ~7ULL; a < end; a += 8) {
        if (covered(a)) { *shadow_of(a) = value; }
    }
}

/* Mark [begin, begin + size) accessible and [begin + size, end) as value,
 * keeping a partial last granule addressable up to size. */
static void poison_tail(uintptr_t begin, size_t size, uintptr_t end, unsigned char value)
{
    uintptr_t valid = begin + size;
    poison(begin, valid & ~7ULL, 0);
    if (valid & 7) {
        if (covered(valid)) { *shadow_of(valid) = (unsigned char)(valid & 7); }
        valid = (valid | 7) + 1;
    }
    poison(valid, end, value);
}

uint64_t hardening_kasan_reserved(void) { return kasan_ram ? hardening_kasan_bytes(kasan_ram) : 0; }

void hardening_kasan_init(uint64_t ram_bytes)
{
    uintptr_t at = (uintptr_t)(KASAN_SHADOW_BASE + align_up(ram_bytes / 8, PAGE_SIZE));
    page_tracks = (struct page_track *)at;
    at += align_up(ram_bytes / PAGE_SIZE * sizeof(struct page_track), PAGE_SIZE);
    heap_tracks = (struct heap_track *)at;
    at += align_up(HEAP_TRACKS * sizeof(struct heap_track), PAGE_SIZE);
    for (unsigned cpu = 0; cpu < SMP_LOCK_SLOTS; ++cpu) {
        for (unsigned c = 0; c < FAKE_CLASSES; ++c) {
            fakes[cpu].base[c] = at;
            at += (uintptr_t)fake_slots[c] << (6 + c);
        }
    }
    /* Uninstrumented word stores: the MMU may still be off here. */
    for (uint64_t *word = (uint64_t *)(uintptr_t)page_tracks; (uintptr_t)word < at; ++word) { *word = 0; }
    kasan_ram = ram_bytes;
    for (kasan_constructor *constructor = __init_array_start; constructor < __init_array_end; ++constructor) {
        (*constructor)();
    }
    __asan_option_detect_stack_use_after_return = 1;
}

/* Return addresses from the frame-record chain, as offsets from the start of
 * the kernel text plus one, so 0 means none. */
static void capture(uint32_t *out, unsigned skip)
{
    uintptr_t fp = (uintptr_t)__builtin_frame_address(0);
    unsigned n = 0;
    for (unsigned depth = 0; depth < 24 && n < TRACE && fp && !(fp & 15) && covered(fp); ++depth) {
        const uintptr_t *record = (const uintptr_t *)fp;
        uintptr_t next = record[0], lr = pac_strip(record[1]);
        if (depth >= skip && lr > (uintptr_t)__text_start) { out[n++] = (uint32_t)(lr - (uintptr_t)__text_start) + 1; }
        if (next <= fp) { break; }
        fp = next;
    }
    while (n < TRACE) { out[n++] = 0; }
}

static void print_trace(const char *label, const uint32_t *trace)
{
    console_write("KASAN: ");
    console_write(label);
    for (unsigned i = 0; i < TRACE && trace[i]; ++i) {
        console_write(" pc=");
        console_hex((uintptr_t)__text_start + trace[i] - 1 - 4);
    }
    console_write("\n");
}

static void report_head(const char *kind, const char *access, uintptr_t address, size_t bytes, uintptr_t pc, bool fatal)
{
    if (fatal && !probe_armed) { irq_fatal_stop(); }
    probe_kind = kind;
    console_write("KASAN: ");
    console_write(kind);
    console_write(" ");
    console_write(access);
    console_write(" of size ");
    console_u64(bytes);
    console_write(" at ");
    console_hex(address);
    console_write(" pc=");
    console_hex(pc - 4);
    console_write("\n");
}

/* Ends an access report: a contained probe resumes its driver (no lock is
 * held at an instrumented access), anything else returns to halt. */
static void report_end(void)
{
    uint32_t here[TRACE];
    capture(here, 2);
    print_trace("accessed from:", here);
    if (probe_armed) {
        probe_armed = false;
        /* Everything below the driver's frame is dead after the jump; clear
         * the stack redzones the abandoned frames left in the shadow. */
        if (probe_sp > (uintptr_t)__stack_bottom && probe_sp <= (uintptr_t)__stack_top) {
            poison((uintptr_t)__stack_bottom, probe_sp, 0);
        }
        __builtin_longjmp(probe_jump, 1);
    }
}

static const struct asan_global *global_at(uintptr_t address)
{
    for (unsigned t = 0; t < global_table_count; ++t) {
        for (size_t i = 0; i < global_counts[t]; ++i) {
            const struct asan_global *g = &global_tables[t][i];
            if (address >= g->begin && address - g->begin < g->size_with_redzone) { return g; }
        }
    }
    return NULL;
}

/* The frame header the compiler writes at a frame's base: magic, the
 * variable description and the function's address. */
static const uintptr_t *frame_at(uintptr_t address)
{
    for (uintptr_t at = address & ~7ULL, low = address > 8192 ? address - 8192 : 0; at > low; at -= 8) {
        const uintptr_t *word = (const uintptr_t *)at;
        if (!covered(at) || *shadow_of(at) == SHADOW_PAGE_FREE) { return NULL; }
        uint32_t magic = (uint32_t)word[0];
        if ((magic == FRAME_MAGIC || magic == FRAME_RETIRED) && covered(word[1]) && word[2] > (uintptr_t)__text_start) {
            return word;
        }
    }
    return NULL;
}

static struct page_track *page_track(uintptr_t address)
{ return covered(address) ? &page_tracks[(address - KASAN_RAM_BASE) / PAGE_SIZE] : NULL; }

static void flat_report(uintptr_t address, size_t bytes, bool write, uintptr_t pc, unsigned char value)
{
    const char *access = write ? "write" : "read";
    if (value == SHADOW_PAGE_FREE) {
        report_head("page-use-after-free", access, address, bytes, pc, true);
        const struct page_track *track = page_track(address);
        print_trace("page allocated by:", track->alloc);
        print_trace("page freed by:", track->free);
    } else if (value == SHADOW_GLOBAL || (value < 8 && global_at(address))) {
        report_head("global-buffer-overflow", access, address, bytes, pc, true);
        const struct asan_global *g = global_at(address);
        if (g) {
            console_write("KASAN: global ");
            console_write(g->name);
            console_write(" at ");
            console_hex(g->begin);
            console_write(" size ");
            console_u64(g->size);
            console_write(" defined in ");
            console_write(g->module);
            console_write("\n");
        }
    } else {
        report_head(
            value == 0xf5                                                     ? "stack-use-after-return"
                : value == 0xf8                                               ? "stack-use-after-scope"
                : value >= 0xf1 && value <= 0xf3                              ? "stack-buffer-overflow"
                : value == SHADOW_ALLOCA_LEFT || value == SHADOW_ALLOCA_RIGHT ? "alloca-buffer-overflow"
                                                                              : "wild-access",
            access, address, bytes, pc, true);
        const uintptr_t *frame = frame_at(address);
        if (frame) {
            console_write("KASAN: frame of pc=");
            console_hex(frame[2]);
            console_write((uint32_t)frame[0] == FRAME_RETIRED ? " (returned)" : "");
            console_write(" variables: ");
            console_write((const char *)frame[1]);
            console_write("\n");
        }
    }
    report_end();
}

static void flat_check(uintptr_t address, size_t bytes, bool write, uintptr_t pc)
{
    if (!kasan_ram || !covered(address)) { return; }
    uintptr_t end = address + bytes;
    if (end < address || !covered(end - 1)) { end = KASAN_RAM_BASE + kasan_ram; }
    for (uintptr_t at = address; at < end;) {
        if (!(at & 63) && end - at >= 64 && !*(const uint64_t *)(uintptr_t)shadow_of(at)) {
            at += 64;
            continue;
        }
        unsigned char value = *shadow_of(at);
        uintptr_t granule = at & ~7ULL, last = end - 1 < granule + 7 ? end - 1 : granule + 7;
        if (value && (value >= 8 || (last & 7) >= value)) {
            flat_report(value >= 8 ? at : granule + value, bytes, write, pc, value);
            failure_at(write ? "KASAN: poisoned write at " : "KASAN: poisoned read at ", at, pc);
        }
        at = granule + 8;
    }
}

static struct heap_track *heap_track(size_t index, bool claim)
{
    struct heap_track *track = &heap_tracks[index % HEAP_TRACKS];
    if (claim) {
        *track = (struct heap_track){.page = (uint32_t)index + 1};
        return track;
    }
    return track->page == index + 1 ? track : NULL;
}

void hardening_heap_object(uintptr_t base, bool allocated)
{
    if (!kasan_ram || base < MMU_HEAP_BASE || base - MMU_HEAP_BASE >= MMU_HEAP_SIZE) { return; }
    size_t index = (base - MMU_HEAP_BASE) / PAGE_SIZE;
    struct heap_track *track = heap_track(index, allocated);
    if (allocated) {
        track->bytes = __atomic_load_n(&shadow[index], __ATOMIC_ACQUIRE);
        capture(track->alloc, 1);
    } else if (track) {
        track->freed = 1;
        capture(track->free, 1);
    }
}

static void heap_details(const struct heap_track *track)
{
    if (!track) { return; }
    console_write("KASAN: object at ");
    console_hex(MMU_HEAP_BASE + (uint64_t)(track->page - 1) * PAGE_SIZE);
    console_write(" size ");
    console_u64(track->bytes);
    console_write("\n");
    print_trace("allocated by:", track->alloc);
    if (track->freed) { print_trace("freed by:", track->free); }
}

void hardening_heap_bad_free(uintptr_t base)
{
    if (!kasan_ram || base < MMU_HEAP_BASE || base - MMU_HEAP_BASE >= MMU_HEAP_SIZE) { return; }
    const struct heap_track *track = heap_track((base - MMU_HEAP_BASE) / PAGE_SIZE, false);
    bool twice = track && track->freed && base % PAGE_SIZE == 0;
    /* The heap holds its lock here and refuses the free, so the report
     * returns instead of jumping, and the system carries on. */
    report_head(twice ? "double-free" : "invalid-free", "free", base, 0, (uintptr_t)__builtin_return_address(0), false);
    heap_details(track);
    console_write("KASAN: the heap refused the free.\n");
}

static void heap_report(uintptr_t address, size_t bytes, bool write, uintptr_t pc, size_t index)
{
    if (!kasan_ram) { return; }
    const char *access = write ? "write" : "read";
    const struct heap_track *track = heap_track(index, false);
    if (track && !track->freed && __atomic_load_n(&shadow[index], __ATOMIC_ACQUIRE)) {
        report_head("heap-buffer-overflow", access, address, bytes, pc, true);
    } else if (track && track->freed) {
        report_head("heap-use-after-free", access, address, bytes, pc, true);
    } else if (index + 1 < MMU_HEAP_SIZE / PAGE_SIZE && (track = heap_track(index + 1, false)) && !track->freed) {
        report_head("heap-buffer-underflow", access, address, bytes, pc, true);
    } else {
        report_head("wild-heap-access", access, address, bytes, pc, true);
        track = NULL;
    }
    heap_details(track);
    report_end();
}

void hardening_pages(uint64_t page, unsigned count, bool allocated)
{
    if (!kasan_ram) { return; }
    uintptr_t base = (uintptr_t)(page * PAGE_SIZE);
    for (unsigned i = 0; i < count; ++i) {
        struct page_track *track = page_track(base + (uintptr_t)i * PAGE_SIZE);
        if (!track) { return; }
        capture(allocated ? track->alloc : track->free, 2);
    }
    poison(base, base + (uintptr_t)count * PAGE_SIZE, allocated ? 0 : SHADOW_PAGE_FREE);
}

void hardening_page_bad_free(uint64_t page)
{
    uintptr_t address = (uintptr_t)(page * PAGE_SIZE);
    if (!kasan_ram || !covered(address)) { return; }
    bool twice = *shadow_of(address) == SHADOW_PAGE_FREE;
    /* Under the PMM lock, which refuses the free: report and return. */
    report_head(
        twice ? "page-double-free" : "page-invalid-free", "free", address, PAGE_SIZE,
        (uintptr_t)__builtin_return_address(0), false);
    const struct page_track *track = page_track(address);
    print_trace("page allocated by:", track->alloc);
    if (twice) { print_trace("page freed by:", track->free); }
    console_write("KASAN: the page allocator refused the free.\n");
}

void hardening_copy_raw(void *destination, const void *source, size_t bytes)
{
    volatile unsigned char *out = destination;
    const volatile unsigned char *in = source;
    while (bytes--) { *out++ = *in++; }
}

/* Globals (GCC --param=asan-globals=1): each module's constructor passes its
 * table; the redzone after every object is poisoned. */
void __asan_register_globals(const struct asan_global *globals, size_t count);
void __asan_register_globals(const struct asan_global *globals, size_t count)
{
    if (global_table_count < GLOBAL_TABLES) {
        global_tables[global_table_count] = globals;
        global_counts[global_table_count++] = count;
    }
    for (size_t i = 0; i < count; ++i) {
        const struct asan_global *g = &globals[i];
        poison_tail(g->begin, g->size, g->begin + g->size_with_redzone, SHADOW_GLOBAL);
        ++globals_registered;
    }
}
void __asan_unregister_globals(const struct asan_global *globals, size_t count);
void __asan_unregister_globals(const struct asan_global *globals, size_t count)
{
    (void)globals;
    (void)count; /* Kernel modules are never unloaded. */
}

/* Fake frames: the compiler asks for one when use-after-return detection is
 * on and falls back to the real stack when this returns 0. */
static uintptr_t stack_malloc(unsigned c, size_t bytes)
{
    if (!kasan_ram || c >= FAKE_CLASSES || bytes > (64u << c)) { return 0; }
    uint64_t flags = irq_save();
    unsigned cpu = smp_current_slot();
    uintptr_t found = 0;
    if (cpu < SMP_LOCK_SLOTS) {
        struct fake_stack *fake = &fakes[cpu];
        for (unsigned tries = 0; tries < fake_slots[c] && !found; ++tries) {
            unsigned slot = fake->next[c];
            fake->next[c] = (slot + 1) % fake_slots[c];
            uintptr_t frame = fake->base[c] + ((uintptr_t)slot << (6 + c));
            /* A frame still in use keeps the compiler's magic at its base.
             * Claim it now, before an interrupt could ask for a frame, and
             * clear its shadow: the prologue writes only nonzero shadow
             * words and leaves a returned owner's 0xf5 under variables. */
            if ((uint32_t)*(const uint64_t *)frame != FRAME_MAGIC) {
                *(uint64_t *)frame = FRAME_MAGIC;
                poison(frame, frame + (64u << c), 0);
                fake->flags[c][slot] = 1;
                *(uintptr_t *)(frame + (64u << c) - sizeof(uintptr_t)) = (uintptr_t)&fake->flags[c][slot];
                found = frame;
            }
        }
    }
    irq_restore(flags);
    return found;
}
static void stack_free(uintptr_t frame, size_t bytes)
{
    *(uint64_t *)frame = FRAME_RETIRED;
    poison(frame, frame + bytes, 0xf5);
}
#define FAKE_CLASS(c) \
    uintptr_t __asan_stack_malloc_##c(size_t bytes); \
    uintptr_t __asan_stack_malloc_##c(size_t bytes) { return stack_malloc(c, bytes); } \
    void __asan_stack_free_##c(uintptr_t frame, size_t bytes); \
    void __asan_stack_free_##c(uintptr_t frame, size_t bytes) { stack_free(frame, bytes); }
FAKE_CLASS(0)
FAKE_CLASS(1)
FAKE_CLASS(2)
FAKE_CLASS(3)
FAKE_CLASS(4)
FAKE_CLASS(5)
FAKE_CLASS(6)
FAKE_CLASS(7)
FAKE_CLASS(8)
FAKE_CLASS(9)
FAKE_CLASS(10)

void __asan_alloca_poison(uintptr_t address, size_t size);
void __asan_alloca_poison(uintptr_t address, size_t size)
{
    poison(address - 32, address, SHADOW_ALLOCA_LEFT);
    poison_tail(address, size, align_up(address + size, 32) + 32, SHADOW_ALLOCA_RIGHT);
}
void __asan_allocas_unpoison(uintptr_t top, uintptr_t bottom);
void __asan_allocas_unpoison(uintptr_t top, uintptr_t bottom)
{
    if (top < bottom) { poison(top, bottom, 0); }
}

/* kasantest: twelve seeded bugs in an instrumented object, each contained. */
struct kasan_probe {
    void (*run)(void);
    const char *kind;
};
extern const struct kasan_probe kasan_probes[];
extern const unsigned kasan_probe_count;
extern void kasan_probe_cleanup(void);

static bool __attribute__((noinline)) probe_reported(void (*run)(void))
{
    probe_kind = NULL;
    if (__builtin_setjmp(probe_jump)) { return true; }
    __asm__ volatile("mov %0, sp" : "=r"(probe_sp));
    probe_armed = true;
    run();
    probe_armed = false;
    /* A refused double free reports without jumping. */
    return probe_kind != NULL;
}

static bool kasan_command(const char *command)
{
    if (!equal(command, "kasantest") && !equal(command, "kasaninfo")) { return false; }
    if (equal(command, "kasaninfo")) {
        console_write("KASAN whole-kernel shadow ram_bytes=");
        console_u64(kasan_ram);
        console_write(" shadow=");
        console_hex(KASAN_SHADOW_BASE);
        console_write(" globals=");
        console_u64(globals_registered);
        console_write(" modules=");
        console_u64(global_table_count);
        console_write(" use_after_return=");
        console_write(__asan_option_detect_stack_use_after_return ? "on" : "off");
        console_write("\n");
        return true;
    }
    if (!kasan_ram) {
        console_write("FAIL: KASAN shadow is not active.\n");
        return true;
    }
    unsigned found = 0;
    for (unsigned i = 0; i < kasan_probe_count; ++i) {
        bool reported = probe_reported(kasan_probes[i].run);
        bool match = reported && probe_kind && equal(probe_kind, kasan_probes[i].kind);
        kasan_probe_cleanup();
        found += match;
        console_write(match ? "kasantest " : "FAIL: kasantest ");
        console_u64(i + 1);
        console_write(" ");
        console_write(kasan_probes[i].kind);
        console_write(match ? " reported\n" : reported ? " reported as another kind\n" : " not reported\n");
    }
    console_write(found == kasan_probe_count ? "PASS: kasantest reported " : "FAIL: kasantest reported ");
    console_u64(found);
    console_write("/");
    console_u64(kasan_probe_count);
    console_write(" seeded bugs.\n");
    return true;
}
#endif

/* This object is the uninstrumented runtime. Keep deliberate test probes in
 * a regular instrumented object so they exercise compiler callbacks. */
extern void hardening_probe(volatile unsigned char *, unsigned);
extern unsigned hardening_canary_probe(void);
static bool unmapped(uintptr_t address)
{
    uint64_t translation;
    __asm__ volatile("at s1e1r,%1; isb; mrs %0,par_el1" : "=r"(translation) : "r"(address) : "memory");
    return (translation & 1) != 0;
}

static bool equal(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

bool hardening_command(const char *command)
{
#ifdef OUROS_KASAN_FULL
    if (kasan_command(command)) { return true; }
#endif
#ifdef OUROS_KCSAN
    if (races_command(command)) { return true; }
#endif
    if (equal(command, "canarycheck")) {
        (void)hardening_canary_probe();
        console_write("FAIL: stack canary did not trap.\n");
        return true;
    }
    bool uaf = equal(command, "kasanuaf"), overflow = equal(command, "kasanoverflow");
    if (!uaf && !overflow && !equal(command, "guardedfree")) { return false; }
    unsigned char *object = kmalloc(9);
    if (!object) {
        console_write("Hardening test could not allocate.\n");
        return true;
    }
    if (overflow) {
        hardening_probe(object, 9);
    } else {
        uintptr_t saved = (uintptr_t)object;
        bool guards = unmapped(saved - 1) && unmapped(saved + PAGE_SIZE);
        (void)kfree(object);
        if (uaf) {
            hardening_probe((void *)saved, 0);
        } else {
            void *replacement = kmalloc(9);
            bool clean = replacement && (uintptr_t)replacement != saved && guards && unmapped(saved);
            if (kfree(replacement) && clean) {
                console_write("PASS: freed kernel heap VA is unmapped with both guard pages intact.\n");
                return true;
            }
        }
    }
    console_write("FAIL: memory hardening test did not trap.\n");
    return true;
}
