#include "mmu.h"
#include "console.h"
#include "cpu.h"
#include "exception.h"
#include "heap.h"
#include "irq.h"
#include "task.h"
#include "arm_platform.h"
#include "hardening.h"
#include "ro_after_init.h"
extern unsigned char __text_start[], __text_end[], __rodata_end[], __kernel_end[], __stack_guard[], __stack_bottom[],
    __stack_top[];
extern unsigned char __cpu_bss_start[], __cpu_bss_end[];
#ifdef OUROS_PI5
#include "rp1_dma_test.h"
#endif
extern unsigned char mmu_probe_read_fault[], mmu_probe_read_resume[], mmu_probe_write_fault[], mmu_probe_write_resume[],
    mmu_probe_exec_resume[], mmu_text_marker[], mmu_rodata_marker[];
extern void mmu_arch_enable(uint64_t root, uint64_t tcr, uint64_t mair, uint64_t cache_mask);
extern unsigned mmu_probe_read(uintptr_t address);
extern unsigned mmu_probe_write(uintptr_t address);
extern unsigned mmu_probe_exec(uintptr_t address);
extern unsigned mmu_probe_pac(void), mmu_probe_bti(void);
extern unsigned char mmu_probe_pac_fault[], mmu_probe_pac_resume[], mmu_probe_bti_target[], mmu_probe_bti_resume[];
static struct mmu_tables tables;
static struct mmu_plan plan;
static struct mmu_fault_expect expected;
static struct {
    const char *board;
    uintptr_t dtb, dma_scratch;
    bool attempted, active, writeback, cache_text;
    enum mmu_result result;
    uint64_t tcr, mmfr0, last_esr;
    unsigned tests, passed_mask;
    bool observed;
} state;
enum {
    DEVICE_ROOT_SLOT = 510,
    DEVICE_WINDOW_PAGES = 4,
    DEVICE_TABLE_PAGES = 3,
    SMP_ROOT_SLOT = 511,
    SMP_LEAF = 2,
    SMP_PAGE_A = 3,
    SMP_PAGE_B = 4,
    SMP_PAGES = 5
};
#define DEVICE_ALIAS_VA ((uint64_t)DEVICE_ROOT_SLOT << 30)
#define SMP_ALIAS_VA ((uint64_t)SMP_ROOT_SLOT << 30)
#define SMP_PATTERN 0x13579bdf2468ace0ULL
static uint64_t smp_root;
static uint64_t smp_allocation;
static unsigned smp_pages;
static bool same(const char *a, const char *b)
{
    if (!a || !b) { return false; }
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}
static uint64_t sctlr(void)
{
    uint64_t x;
    __asm__ volatile("mrs %0, sctlr_el1" : "=r"(x));
    return x;
}
static uint64_t current_root(void)
{
    uint64_t x;
    __asm__ volatile("mrs %0, ttbr0_el1" : "=r"(x));
    return x;
}
bool mmu_enabled(void) { return !!(sctlr() & 1); }
static bool pan_supported(void)
{
    uint64_t features;
    __asm__ volatile("mrs %0,id_aa64mmfr1_el1" : "=r"(features));
    return ((features >> 20) & 15u) != 0;
}
uint64_t mmu_kernel_return_pstate(void)
{
    /* EL1h, DAIF masked. SPSR.PAN is RES0 on CPUs without FEAT_PAN. */
    return 0x3c5 | (pan_supported() ? 1ULL << 22 : 0);
}
static void enable_pan(void)
{
    if (!pan_supported()) { return; }
    uint64_t control = sctlr() & ~(1ULL << 23); /* SPAN=0 also sets PAN on exception entry. */
    __asm__ volatile("msr sctlr_el1,%0; isb; .inst 0xd500419f" ::"r"(control) : "memory");
}
static uint64_t cache_mask(void) { return (state.writeback ? 4 : 0) | (state.cache_text ? 0x1000 : 0); }
static bool readback(void)
{
    uint64_t other, tcr, mair;
    __asm__ volatile("mrs %0, ttbr1_el1" : "=r"(other));
    __asm__ volatile("mrs %0, tcr_el1" : "=r"(tcr));
    __asm__ volatile("mrs %0, mair_el1" : "=r"(mair));
    uint64_t expected = 0x80001 | cache_mask();
    return current_root() == tables.physical && !other && tcr == state.tcr && mair == MMU_MAIR &&
        (sctlr() & 0x81005) == expected;
}
bool mmu_writeback_active(void) { return state.active && state.writeback && readback(); }
bool mmu_writeback_buffer(uint64_t physical, size_t bytes)
{ return mmu_writeback_active() && mmu_plan_range(&plan, physical, bytes, MMU_WB); }
bool mmu_dma_compatible(void)
{
    uint64_t control = sctlr();
    return control & 1 ? state.active && readback() : !(control & 0x1004);
}
bool mmu_device_mapped(uint64_t base, size_t bytes)
{ return state.active && readback() && mmu_plan_range(&plan, base, bytes, MMU_DEVICE); }
bool mmu_dma_buffer(uint64_t physical, size_t bytes)
{
    if (!bytes || bytes - 1 > UINT64_MAX - physical || !mmu_dma_compatible()) { return false; }
    if (mmu_enabled()) { return mmu_plan_range(&plan, physical, bytes, MMU_RW); }
    for (unsigned pool = PAGE_POOL_HEAP; pool < PAGE_POOL_COUNT; ++pool) {
        struct memory_range range = page_pool_range(pool);
        if (range.size && physical < range.base + range.size &&
            (physical >= range.base || bytes > range.base - physical)) {
            return false;
        }
    }
    return true;
}
bool mmu_device_window(uint64_t physical, size_t bytes, void (*access)(uintptr_t, void *), void *context)
{
    if (!access || !state.active || !readback() || tables.entries[0][DEVICE_ROOT_SLOT] || !physical ||
        physical % PAGE_SIZE || !bytes || bytes % PAGE_SIZE || bytes > DEVICE_WINDOW_PAGES * PAGE_SIZE ||
        physical >= MMU_VA_LIMIT || bytes > MMU_VA_LIMIT - physical) {
        return false;
    }
    struct memory_map map;
    if (!memory_boot_map(&map)) { return false; }
    for (unsigned i = 0; i < map.ram_count; ++i) {
        const struct memory_range *ram = &map.ram[i];
        if (physical < ram->base + ram->size && ram->base < physical + bytes) { return false; }
    }
    for (unsigned i = 0; i < plan.count; ++i) {
        const struct mmu_region *region = &plan.regions[i];
        if (region->kind != MMU_DEVICE && physical < region->base + region->size && region->base < physical + bytes) {
            return false;
        }
    }
    uint64_t flags = irq_save(), root;
    if (!page_alloc_run(DEVICE_TABLE_PAGES, &root)) {
        irq_restore(flags);
        return false;
    }
    (void)page_set_kind(root, DEVICE_TABLE_PAGES, PAGE_KIND_TABLE, 0);
    bool ready = mmu_dma_buffer(root, DEVICE_TABLE_PAGES * PAGE_SIZE);
    if (ready) {
        const size_t words = PAGE_SIZE / sizeof(uint64_t);
        uint64_t *scratch = (uint64_t *)(uintptr_t)root;
        for (size_t i = 0; i < words; ++i) { scratch[i] = tables.entries[0][i]; }
        for (size_t i = words; i < DEVICE_TABLE_PAGES * words; ++i) { scratch[i] = 0; }
        scratch[DEVICE_ROOT_SLOT] = (root + PAGE_SIZE) | 3u;
        scratch[words] = (root + 2 * PAGE_SIZE) | 3u;
        for (size_t i = 0; i < bytes / PAGE_SIZE; ++i) {
            scratch[2 * words + i] = mmu_page_descriptor(physical + i * PAGE_SIZE, MMU_DEVICE);
        }
        mmu_switch_root(root);
        access((uintptr_t)DEVICE_ALIAS_VA, context);
        mmu_switch_root(tables.physical);
        if (!readback()) {
            console_write("FATAL: device window kernel root restore failed.\n");
            cpu_halt();
        }
    }
    bool released = page_free_run(root, DEVICE_TABLE_PAGES);
    irq_restore(flags);
    return ready && released;
}
unsigned mmu_asid_bits(void) { return (state.tcr >> 36) & 1 ? 16 : 8; }

bool mmu_user_page(uint64_t physical)
{
    struct memory_range pool = page_pool_range(PAGE_POOL_USER);
    if (!pool.size) { return mmu_dma_buffer(physical, PAGE_SIZE); }
    return physical >= pool.base && physical - pool.base <= pool.size - PAGE_SIZE && state.cache_text && state.active &&
        readback() && mmu_plan_range(&plan, physical, PAGE_SIZE, MMU_WB);
}
unsigned mmu_zero_cacheable_page(uint64_t physical)
{
    if (physical % PAGE_SIZE || !state.active || (sctlr() & 5) != 5 ||
        !mmu_plan_range(&plan, physical, PAGE_SIZE, MMU_WB)) {
        return 0;
    }
    uint64_t dczid;
    __asm__ volatile("mrs %0, dczid_el0" : "=r"(dczid));
    unsigned block = 4u << (dczid & 15);
    if ((dczid & 16) || block > PAGE_SIZE) { return 0; }
    for (unsigned i = 0; i < PAGE_SIZE; i += block) { __asm__ volatile("dc zva, %0" ::"r"(physical + i) : "memory"); }
    return block;
}
static void data_cache(uint64_t control)
{ __asm__ volatile("dsb sy; msr sctlr_el1, %0; isb" ::"r"(control) : "memory"); }

unsigned mmu_dma_cache_begin(uint64_t physical)
{
    uint64_t ctr, daif;
    __asm__ volatile("mrs %0, ctr_el0; mrs %1, daif" : "=r"(ctr), "=r"(daif));
    unsigned stride = 4u << ((ctr >> 16) & 15);
    if (!(daif & 0x80) || stride > PAGE_SIZE || physical % PAGE_SIZE || !state.active || !readback() ||
        physical != state.dma_scratch || !mmu_plan_range(&plan, physical, PAGE_SIZE, MMU_WB)) {
        return 0;
    }
    if (!state.writeback) { data_cache(sctlr() | 4); }
    return stride;
}

void mmu_dma_cache_handoff(uint64_t physical, unsigned stride)
{
    for (unsigned i = 0; i < PAGE_SIZE; i += stride) {
        __asm__ volatile("dc civac, %0" ::"r"(physical + i) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

void mmu_dma_cache_receive(uint64_t physical, unsigned stride)
{
    __asm__ volatile("dsb sy" ::: "memory");
    for (unsigned i = 0; i < PAGE_SIZE; i += stride) { __asm__ volatile("dc ivac, %0" ::"r"(physical + i) : "memory"); }
    __asm__ volatile("dsb sy" ::: "memory");
}

void mmu_dma_cache_end(uint64_t physical, unsigned stride, bool quiesced)
{
    if (quiesced) { mmu_dma_cache_handoff(physical, stride); }
    if (!state.writeback) { data_cache(sctlr() & ~4ULL); }
}
void mmu_clean_user_code(uint64_t physical)
{
    if (!page_pool_range(PAGE_POOL_USER).size) { return; }
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    unsigned stride = 4u << ((ctr >> 16) & 15);
    for (unsigned i = 0; i < PAGE_SIZE; i += stride) { __asm__ volatile("dc cvau, %0" ::"r"(physical + i) : "memory"); }
}
void mmu_publish_user_code(void)
{
    /* Complete any page cleans and synchronize instruction fetch before dispatch. */
    if (state.cache_text) {
        __asm__ volatile("dsb ish; ic ialluis; dsb ish; isb" ::: "memory");
    } else {
        __asm__ volatile("dsb sy; ic iallu; dsb sy; isb" ::: "memory");
    }
}
void mmu_setup(const char *board, uintptr_t dtb, bool cache_text)
{
    state.board = board;
    state.dtb = dtb;
    state.cache_text = cache_text;
}
static void initialize(void)
{
    if (state.attempted || mmu_enabled()) {
        console_write("MMU activation already attempted or MMU already on; use mmuinfo. No table rebuild.\n");
        return;
    }
    if (irq_timer_running()) {
        console_write("MMU activation deferred: timerstop first, then mmuinit. No activation attempt consumed.\n");
        return;
    }
    state.attempted = true;
    state.result = MMU_STATE;
    uint64_t daif;
    __asm__ volatile("mrs %0, daif" : "=r"(daif));
    __asm__ volatile("mrs %0, id_aa64mmfr0_el1" : "=r"(state.mmfr0));
    if (cpu_el() != 1 || (sctlr() & 0x1005) || (daif & 0x3c0) != 0x3c0) { goto failed; }
    enum mmu_profile profile;
    if (same(state.board, "qemu_virt")) {
        profile = MMU_QEMU;
    } else if (same(state.board, "rpi5-header") || same(state.board, "rpi5")) {
        profile = MMU_PI5;
    } else if (same(state.board, "rpi_zero2w")) {
        profile = MMU_BCM283X;
    } else {
        state.result = MMU_ARGUMENT;
        goto failed;
    }
    struct memory_map map;
    if (!memory_boot_map(&map)) {
        state.result = MMU_RAM;
        goto failed;
    }
    state.writeback = map.pools[PAGE_POOL_HEAP].size != 0;
    state.cache_text = state.cache_text && state.writeback;
    const struct mmu_layout layout = {
        (uintptr_t)__text_start,
        (uintptr_t)__text_end,
        (uintptr_t)__rodata_end,
        (uintptr_t)__kernel_end,
        (uintptr_t)__stack_guard,
        (uintptr_t)__stack_bottom,
        (uintptr_t)__stack_top,
        (uintptr_t)tables.entries,
        state.dtb,
        map.dtb_size,
        (uintptr_t)task_stacks,
        TASK_STACK_COUNT,
#ifdef OUROS_PI5
        rp1_dma_scratch_address(),
#else
        0,
#endif
        state.cache_text,
        {(uintptr_t)__cpu_bss_start, (uintptr_t)__cpu_bss_end - (uintptr_t)__cpu_bss_start}};
    state.result = mmu_plan_make(&map, profile, &layout, &plan);
    if (state.result != MMU_OK) { goto failed; }
    uint64_t end = plan.regions[plan.count - 1].base + plan.regions[plan.count - 1].size;
    if (!mmu_cpu_config(state.mmfr0, end, &state.tcr)) {
        state.result = MMU_CPU;
        goto failed;
    }
#ifdef OUROS_BRANCH_PROTECTION
    mmu_guard_text(branch_bti_supported()); /* BTI landing pads exist only in these builds. */
#endif
    state.result = mmu_tables_build(&tables, (uintptr_t)tables.entries, &plan);
    if (state.result != MMU_OK) { goto failed; }
    if (!mmu_heap_prepare(tables.entries[0])) {
        state.result = MMU_OVERLAP;
        goto failed;
    }
    state.dma_scratch = layout.dma_scratch;
    console_write(
        map.pools[PAGE_POOL_USER].size
            ? "Enabling EL1 MMU: write-back kernel text, heap and EL0 backing, non-cacheable DMA, D/I caches on.\n"
            : state.cache_text
            ? "Enabling EL1 MMU: write-back kernel text and heap, non-cacheable DMA, D/I caches on.\n"
            : state.writeback
            ? "Enabling EL1 MMU: write-back heap, non-cacheable DMA, D-cache on, I-cache off.\n"
            : "Enabling EL1 MMU: identity mappings, RAM Normal-NC, devices nGnRnE; I/D caches stay off.\n");
    mmu_arch_enable(tables.physical, state.tcr, MMU_MAIR, cache_mask());
    state.active = readback();
    enable_pan();
#ifdef OUROS_KASLR
    console_write("KASLR: heap base=");
    console_hex(MMU_HEAP_BASE);
    console_write(" kernel stacks=");
    console_hex(MMU_KSTACK_BASE);
    console_write(" slot=");
    console_u64(MMU_HEAP_BASE >> 30);
    console_write(" entropy=");
    console_write(mmu_heap_entropy());
    console_write("\n");
    if (mmu_heap_entropy()[0] == 't') {
        console_write("Security: no firmware rng-seed or RNDR; the KASLR slot uses a guessable timer seed.\n");
    }
#endif
    if (!state.active) {
        console_write("FATAL: MMU control readback differs from prepared policy.\n");
        cpu_halt();
    }
    console_write(
        "MMU enabled: kernel code RO executable; constants/DTB/tables RO XN; data RW XN; null/stack guard unmapped.\n");
    return;
failed:
    console_write("MMU activation refused before register changes: ");
    console_write(mmu_result_text(state.result));
    console_write(". Existing monitor remains available.\n");
}
bool mmu_ensure_enabled(void)
{
    if (!mmu_enabled()) { initialize(); }
    return state.active && readback();
}
bool mmu_enable_secondary(void)
{
    if (!state.active) { return false; }
    mmu_arch_enable(tables.physical, state.tcr, MMU_MAIR, cache_mask());
    enable_pan();
    return readback();
}

bool mmu_smp_prepare(void)
{
    if (smp_pages || !state.active || !readback() || tables.entries[0][SMP_ROOT_SLOT] ||
        !page_alloc_run(SMP_PAGES, &smp_allocation)) {
        return false;
    }
    smp_pages = SMP_PAGES;
    const size_t words = PAGE_SIZE / sizeof(uint64_t);
    uint64_t base = smp_allocation;
    if (!mmu_dma_buffer(base, SMP_PAGES * PAGE_SIZE)) {
        (void)mmu_smp_release();
        return false;
    }
    uint64_t *scratch = (uint64_t *)(uintptr_t)base;
    for (size_t i = 0; i < words; ++i) { scratch[i] = tables.entries[0][i]; }
    for (size_t i = words; i < SMP_PAGES * words; ++i) { scratch[i] = 0; }
    scratch[SMP_ROOT_SLOT] = (base + PAGE_SIZE) | 3u;
    scratch[words] = (base + SMP_LEAF * PAGE_SIZE) | 3u;
    scratch[SMP_LEAF * words] = mmu_page_descriptor(base + SMP_PAGE_A * PAGE_SIZE, MMU_RO);
    scratch[SMP_PAGE_A * words] = SMP_PATTERN;
    scratch[SMP_PAGE_B * words] = ~SMP_PATTERN;
    __atomic_store_n(&smp_root, base, __ATOMIC_RELEASE);
    return true;
}

void mmu_smp_publish(bool second)
{
    uint64_t base = smp_allocation;
    uint64_t *leaf = (uint64_t *)(uintptr_t)(base + SMP_LEAF * PAGE_SIZE);
    __atomic_store_n(leaf, second ? mmu_page_descriptor(base + SMP_PAGE_B * PAGE_SIZE, MMU_RO) : 0, __ATOMIC_RELEASE);
    if (!second) {
        mmu_tlb_sync();
    } else {
        __asm__ volatile("dsb ishst" ::: "memory");
    }
}

bool mmu_smp_observe(enum mmu_smp_check check)
{
    if (check == MMU_SMP_RESTORE) { return mmu_smp_restore(); }
    uint64_t root = __atomic_load_n(&smp_root, __ATOMIC_ACQUIRE), par;
    const uint64_t va = SMP_ALIAS_VA;
    if (!root) { return false; }
    if (check == MMU_SMP_FIRST && current_root() == tables.physical) { mmu_switch_root(root); }
    if (current_root() != root) { return false; }
    __asm__ volatile("dsb ish; isb" ::: "memory");
    __asm__ volatile("at s1e1r, %1; isb; mrs %0, par_el1" : "=r"(par) : "r"(va) : "memory");
    if (check == MMU_SMP_UNMAPPED) { return (par & 0x7f) == 0x0f; } /* L3 translation fault. */
    bool second = check == MMU_SMP_SECOND;
    uint64_t page = root + (second ? SMP_PAGE_B : SMP_PAGE_A) * PAGE_SIZE;
    if ((par & (MMU_OUTPUT_MASK | 1)) != page ||
        *(volatile const uint64_t *)(uintptr_t)va != (second ? ~SMP_PATTERN : SMP_PATTERN)) {
        return false;
    }
    __asm__ volatile("at s1e1w, %1; isb; mrs %0, par_el1" : "=r"(par) : "r"(va) : "memory");
    if ((par & 0x7f) != 0x1f) { return false; } /* L3 permission fault. */
    __asm__ volatile("at s1e0r, %1; isb; mrs %0, par_el1" : "=r"(par) : "r"(va) : "memory");
    return (par & 0x7f) == 0x1f;
}

bool mmu_smp_restore(void)
{
    uint64_t root = __atomic_load_n(&smp_root, __ATOMIC_ACQUIRE);
    if (!root) { return true; }
    if (current_root() != tables.physical) { mmu_switch_root(tables.physical); }
    return current_root() == tables.physical;
}

bool mmu_smp_release(void)
{
    if (!mmu_smp_restore()) { return false; }
    if (__atomic_load_n(&smp_root, __ATOMIC_ACQUIRE)) {
        uint64_t *scratch = (uint64_t *)(uintptr_t)smp_allocation;
        for (size_t i = 0; i < SMP_PAGES * PAGE_SIZE / sizeof(*scratch); ++i) { scratch[i] = 0; }
        __atomic_store_n(&smp_root, 0, __ATOMIC_RELEASE);
    }
    if (smp_pages && !page_free_run(smp_allocation, smp_pages)) { return false; }
    smp_pages = 0;
    return true;
}

static void information(void)
{
    console_write("MMU: ");
    console_write(
        !mmu_enabled()                   ? "off (run mmuinit)"
            : state.active && readback() ? "on; verified identity profile"
                                         : "on; UNRECOGNIZED profile");
    console_write("\nSCTLR_EL1=");
    console_hex(sctlr());
    console_write(" (cache status: cacheinfo)\n");
    if (!state.attempted) { return; }
    console_write("Activation=");
    console_write(mmu_result_text(state.result));
    console_write(" MMFR0=");
    console_hex(state.mmfr0);
    console_write(" TCR_EL1=");
    console_hex(state.tcr);
    console_write("\nTTBR0=");
    console_hex(tables.physical);
    console_write(" MAIR_EL1=");
    console_hex(MMU_MAIR);
    console_write(" tables_used=");
    console_u64(tables.used);
    console_write(" table_capacity=32 (kernel-reserved)\n");
    for (unsigned i = 0; i < plan.count; ++i) {
        console_write("MAP base=");
        console_hex(plan.regions[i].base);
        console_write(" bytes=");
        console_u64(plan.regions[i].size);
        console_write(" ");
        console_write(mmu_kind_text(plan.regions[i].kind));
        console_write("\n");
    }
    console_write("Guard page=");
    console_hex((uintptr_t)__stack_guard);
    console_write(" null page=unmapped tests=");
    console_u64(state.tests);
    console_write(" last_pass_mask=");
    console_hex(state.passed_mask);
    console_write("\n");
}
uintptr_t mmu_handle_probe_abort(uint64_t esr, uintptr_t pc, uintptr_t far)
{
    if (!state.active || !mmu_fault_matches(&expected, esr, pc, far)) { return 0; }
    expected.armed = false;
    state.observed = true;
    state.last_esr = esr;
    return expected.resume;
}
/* A probe that matches an exception class (task 564). */
static bool
probe_class(unsigned (*run)(void), unsigned ec, uintptr_t pc, uintptr_t resume, bool any_pc, const char *name)
{
    state.observed = false;
    expected = (struct mmu_fault_expect){.ec = ec, .pc = pc, .resume = resume, .any_pc = any_pc, .armed = true};
    __asm__ volatile("dsb sy" ::: "memory");
    unsigned fault = run();
    expected.armed = false;
    console_write("probe=");
    console_write(name);
    console_write(" ESR=");
    console_hex(state.observed ? state.last_esr : 0);
    console_write(fault && state.observed ? " caught\n" : " NOT PROTECTED\n");
    return fault && state.observed;
}

static bool probe(uintptr_t address, bool write, bool execute, bool translation)
{
    state.observed = false;
    expected = (struct mmu_fault_expect){
        .write = write,
        .execute = execute,
        .translation = translation,
        .address = address,
        .pc = execute ? address
            : write   ? (uintptr_t)mmu_probe_write_fault
                      : (uintptr_t)mmu_probe_read_fault,
        .resume = execute ? (uintptr_t)mmu_probe_exec_resume
            : write       ? (uintptr_t)mmu_probe_write_resume
                          : (uintptr_t)mmu_probe_read_resume,
        .armed = true};
    __asm__ volatile("dsb sy" ::: "memory");
    unsigned fault = execute ? mmu_probe_exec(address) : write ? mmu_probe_write(address) : mmu_probe_read(address);
    expected.armed = false;
    console_write("probe=");
    console_write(execute ? "data execute" : write ? "read-only write" : "unmapped read");
    console_write(" address=");
    console_hex(address);
    console_write(" ESR=");
    console_hex(state.observed ? state.last_esr : 0);
    console_write(fault && state.observed ? " caught\n" : " NOT PROTECTED\n");
    return fault && state.observed;
}
static void pan_test(void)
{
    if (!pan_supported()) {
        console_write("PAN unavailable on this CPU.\n");
        return;
    }
    if (!mmu_ensure_enabled() || tables.entries[0][DEVICE_ROOT_SLOT]) {
        console_write("PAN test requires an available kernel root.\n");
        return;
    }
    const unsigned pages = 4;
    uint64_t flags = irq_save(), root = 0, par = 1;
    if (!page_alloc_run(pages, &root) || !mmu_dma_buffer(root, pages * PAGE_SIZE)) {
        if (root) { (void)page_free_run(root, pages); }
        irq_restore(flags);
        console_write("PAN scratch allocation failed.\n");
        return;
    }
    const size_t words = PAGE_SIZE / sizeof(uint64_t);
    uint64_t *scratch = (void *)(uintptr_t)root;
    for (size_t i = 0; i < pages * words; ++i) { scratch[i] = i < words ? tables.entries[0][i] : 0; }
    scratch[DEVICE_ROOT_SLOT] = (root + PAGE_SIZE) | 3u;
    scratch[words] = (root + 2 * PAGE_SIZE) | 3u;
    scratch[2 * words] = mmu_page_descriptor(root + 3 * PAGE_SIZE, MMU_RW) | (1ULL << 6) | (1ULL << 11);
    scratch[3 * words] = 0x1234;
    mmu_switch_root(root);
    __asm__ volatile("at s1e0r,%1; isb; mrs %0,par_el1" : "=r"(par) : "r"(DEVICE_ALIAS_VA) : "memory");
    bool denied = !(par & 1) && probe(DEVICE_ALIAS_VA, false, false, false) &&
        probe(DEVICE_ALIAS_VA, true, false, false) && scratch[3 * words] == 0x1234;
    mmu_switch_root(tables.physical);
    if (!readback()) {
        console_write("FATAL: PAN test could not restore kernel root.\n");
        cpu_halt();
    }
    bool freed = page_free_run(root, pages);
    irq_restore(flags);
    console_write(
        denied && freed ? "PASS: PAN blocks EL1 reads and writes to an EL0-accessible alias.\n"
                        : "FAIL: PAN fault or scratch cleanup.\n");
}
static void probe_device_alias(uintptr_t alias, void *context)
{
    uint32_t *value = context;
    (void)exception_mmio_read32(alias + 0xfe8, value); /* GICD_PIDR2 */
}

static bool test_device_window(void)
{
    uint32_t direct = 0, alias = 0;
    if (!exception_mmio_read32(0x08000fe8, &direct) || (direct >> 4 & 15) != 2 ||
        mmu_device_window((uintptr_t)__stack_guard, PAGE_SIZE, probe_device_alias, &alias) ||
        !mmu_device_window(0x08000000, PAGE_SIZE, probe_device_alias, &alias) || alias != direct) {
        return false;
    }
    uint64_t par;
    __asm__ volatile("at s1e1r, %1; isb; mrs %0, par_el1" : "=r"(par) : "r"(DEVICE_ALIAS_VA) : "memory");
    return (par & 1) != 0;
}

bool mmu_test_permissions(void)
{
    if (!state.active || !readback()) {
        console_write("MMU test unavailable: run mmuinit successfully first.\n");
        return false;
    }
    struct page_stats before = pages_stats();
    struct heap_stats heap = heap_get_stats();
    uint32_t *code = kmalloc(16);
    if (!code) {
        console_write("MMU test unavailable: no heap buffer.\n");
        return false;
    }
    *code = 0xd65f03c0u; /* RET if a broken XN policy permits execution. */
    __asm__ volatile("dsb sy; isb" ::: "memory");
    unsigned mask = 0;
    if (probe(0, false, false, true)) { mask |= 1; }
    if (probe((uintptr_t)__stack_guard, false, false, true)) { mask |= 2; }
    if (probe((uintptr_t)mmu_text_marker, true, false, false)) { mask |= 4; }
    if (probe((uintptr_t)mmu_rodata_marker, true, false, false)) { mask |= 8; }
    if (probe((uintptr_t)code, false, true, false)) { mask |= 16; }
    bool device = true;
    if (same(state.board, "qemu_virt")) {
        device = test_device_window();
        console_write(
            device ? "PASS: temporary MMIO alias matched GIC readback and was unmapped.\n"
                   : "FAIL: temporary MMIO alias validation.\n");
    }
    bool good = kfree(code);
    struct page_stats after = pages_stats();
    struct heap_stats final = heap_get_stats();
    good = good && device && mask == 31 && before.free_pages == after.free_pages &&
        before.allocated_pages == after.allocated_pages && heap.objects == final.objects && heap.pages == final.pages &&
        heap.capacity_bytes == final.capacity_bytes && heap_check();
    ++state.tests;
    state.passed_mask = mask;
    console_write(
        good
            ? "PASS: MMU null/guard translation faults, code/constants write faults, data execution fault; heap/PMM counts restored.\n"
            : "FAIL: MMU protection tests.\n");
    return good;
}
enum { ASID_BENCH_ROUNDS = 256 };
static uint64_t switch_ticks(void (*switcher)(uint64_t))
{
    /* Use the same global kernel mappings with both tags. 255 is reserved
     * for this benchmark and never assigned to a user address space. */
    uint64_t root = tables.physical, other = mmu_tagged_root(root, 255);
    uint64_t start = timer_ticks();
    for (unsigned i = 0; i < ASID_BENCH_ROUNDS; ++i) {
        switcher(other);
        switcher(root);
    }
    return timer_ticks() - start;
}

static void asid_bench(void)
{
    if (!state.active || !readback()) {
        console_write("ASID benchmark requires the verified kernel MMU root. Use mmuinit.\n");
        return;
    }
    uint64_t flags = irq_save();
    uint64_t flush_ticks = switch_ticks(mmu_switch_root);
    uint64_t tagged_ticks = switch_ticks(mmu_switch_context);
    bool restored = readback();
    irq_restore(flags);
    console_write("ASID benchmark switches=");
    console_u64(2 * ASID_BENCH_ROUNDS);
    console_write(" counter_hz=");
    console_u64(timer_frequency());
    console_write(" flush_ticks=");
    console_u64(flush_ticks);
    console_write(" tagged_ticks=");
    console_u64(tagged_ticks);
    console_write("\n");
    console_write(
        restored ? "PASS: ASID switch benchmark restored the kernel root.\n" : "FAIL: ASID benchmark root readback.\n");
}

static void cache_info(void)
{
    /* CPU cache bits and geometry first, then the active OurOS profile. */
    cpu_cache_report();
    uint64_t control = sctlr();
    bool selected = page_pool_range(PAGE_POOL_HEAP).size != 0;
    console_write("Cache profile=");
    if (state.active && page_pool_range(PAGE_POOL_USER).size) {
        console_write("write-back EL0, kernel text and heap");
    } else {
        console_write(
            state.active && state.cache_text ? "write-back kernel text and heap"
                : selected                   ? "write-back heap"
                                             : "default");
    }
    console_write(control & 4 ? " D-cache=on" : " D-cache=off");
    console_write(control & 0x1000 ? " I-cache=on\n" : " I-cache=off\n");
    uintptr_t bss = (uintptr_t)__cpu_bss_start;
    size_t bytes = (uintptr_t)__cpu_bss_end - bss;
    if (state.active && bytes) {
        console_write(mmu_plan_range(&plan, bss, bytes, MMU_WB) ? "CPU-only BSS WB" : "CPU-only BSS NC");
        console_write(" base=");
        console_hex(bss);
        console_write(" bytes=");
        console_u64(bytes);
        console_write("\n");
    }
    if (!selected) { return; }
    for (unsigned pool = 0; pool < PAGE_POOL_COUNT; ++pool) {
        struct memory_range range = page_pool_range(pool);
        if (!range.size) { continue; }
        struct page_layout layout = page_pool_layout(pool);
        const char *const labels[PAGE_POOL_COUNT] = {"DMA pool NC", "Heap pool WB", "EL0 pool WB"};
        console_write(labels[pool]);
        console_write(" base=");
        console_hex(range.base);
        console_write(" pages=");
        console_u64(layout.managed);
        console_write(" free=");
        console_u64(layout.free);
        console_write("\n");
    }
}

/* Kernel memory hardening check (task 559). Every kernel mapping must be
 * writable or executable at EL1, never both; a store to kernel text and to
 * read-only data, and an instruction fetch from heap memory, must each be
 * caught and contained by the probe handler. PAC and BTI are reported. */
struct kernel_wx {
    uint64_t writable, executable, readonly, both;
};
static void kernel_wx_walk(const uint64_t *table, unsigned level, struct kernel_wx *out)
{
    for (unsigned i = 0; i < 512; ++i) {
        uint64_t d = table[i];
        if (!(d & 1)) { continue; }
        if (level < 3 && (d & 2)) {
            kernel_wx_walk((const uint64_t *)(uintptr_t)(d & MMU_OUTPUT_MASK), level + 1, out);
            continue;
        }
        uint64_t pages = level == 1 ? 512ULL * 512 : level == 2 ? 512 : 1;
        bool writable = !(d & (1ULL << 7)), executable = !(d & (1ULL << 53));
        if (writable && executable) {
            out->both += pages;
        } else if (writable) {
            out->writable += pages;
        } else if (executable) {
            out->executable += pages;
        } else {
            out->readonly += pages;
        }
    }
}

static const char hardening_rodata[] = "OurOS read-only data probe";

/* Branch protection (task 564). One instruction key A, from boot entropy,
 * serves every CPU; kernel_main and smp_worker_main load it and never
 * return. */
#ifdef OUROS_BRANCH_PROTECTION
static uint64_t pac_key[2] __ro_after_init;
static bool pac_on __ro_after_init;
#endif

static uint64_t isar1(void)
{
    uint64_t value;
    __asm__ volatile("mrs %0, id_aa64isar1_el1" : "=r"(value));
    return value;
}
bool branch_pac_supported(void)
{
    uint64_t value = isar1();
    return ((value >> 4) & 0xf) || ((value >> 8) & 0xf); /* APA or API: address key A. */
}
static bool pac_fpac(void)
{
    uint64_t value = isar1();
    return ((value >> 4) & 0xf) >= 4 || ((value >> 8) & 0xf) >= 4;
}
bool branch_bti_supported(void)
{
    uint64_t pfr1;
    __asm__ volatile("mrs %0, id_aa64pfr1_el1" : "=r"(pfr1));
    return (pfr1 & 0xf) != 0;
}
bool branch_protection_key(uint64_t key[2], bool boot)
{
#ifdef OUROS_BRANCH_PROTECTION
    if (!branch_pac_supported()) { return false; }
    if (boot) {
        const char *source;
        pac_key[0] = hardening_kaslr_entropy(&source);
        pac_key[1] = hardening_kaslr_entropy(&source);
        pac_on = true;
    }
    key[0] = pac_key[0];
    key[1] = pac_key[1];
    return pac_on;
#else
    (void)key;
    (void)boot;
    return false;
#endif
}

/* Read-only after init (task 564). The kernel's tables are mapped
 * read-only, so each 4 KiB descriptor of the section is rewritten through a
 * writable arena alias of its table page. Boot runs this on one CPU before
 * any process or secondary CPU starts. */
extern unsigned char __ro_after_init_start[], __ro_after_init_end[];
static int sealed_pages = -1;
static uint64_t ro_probe __ro_after_init = 0x726f2d696e6974ULL; /* "ro-init" */

static uint64_t *table_of(uint64_t descriptor) { return (uint64_t *)(uintptr_t)(descriptor & MMU_OUTPUT_MASK); }

int mmu_seal_ro_after_init(void)
{
    uintptr_t start = (uintptr_t)__ro_after_init_start, end = (uintptr_t)__ro_after_init_end;
    if (sealed_pages >= 0) { return sealed_pages; }
    if (!state.active || !readback()) { return -1; }
    unsigned pages = 0;
    for (uintptr_t va = start; va < end;) {
        uint64_t d1 = tables.entries[0][(va >> 30) & 511];
        if ((d1 & 3) != 3) { return -1; }
        uint64_t d2 = table_of(d1)[(va >> 21) & 511];
        if ((d2 & 3) != 3) { return -1; } /* A 2 MiB block: the image is mapped in pages. */
        uint64_t *leaf = table_of(d2);
        uintptr_t alias;
        if (mmu_heap_alias((uintptr_t)leaf, &alias) != MMU_HEAP_OK) { return -1; }
        uint64_t *writable = (uint64_t *)alias;
        /* Every page of this section that the same leaf table maps. */
        uintptr_t stop = (va | ((2u << 20) - 1)) + 1;
        if (stop > end) { stop = end; }
        bool ok = true;
        for (; va < stop; va += PAGE_SIZE) {
            unsigned slot = (unsigned)((va >> 12) & 511);
            if ((leaf[slot] & 3) != 3 || (leaf[slot] & MMU_OUTPUT_MASK) != va) {
                ok = false;
                break;
            }
            writable[slot] = leaf[slot] | (1ULL << 7); /* AP[2]: read-only at EL1. */
            ++pages;
        }
        __asm__ volatile("dsb ishst" ::: "memory");
        (void)mmu_heap_unalias(alias);
        if (!ok) { return -1; }
    }
    mmu_tlb_sync();
    sealed_pages = (int)pages;
    return sealed_pages;
}

static void hardening_test(void)
{
    if (!mmu_ensure_enabled()) {
        console_write("Hardening test requires the MMU.\n");
        return;
    }
    struct kernel_wx wx = {0};
    kernel_wx_walk(tables.entries[0], 1, &wx);
    console_write("Kernel mappings pages: writable=");
    console_u64(wx.writable);
    console_write(" executable=");
    console_u64(wx.executable);
    console_write(" read_only=");
    console_u64(wx.readonly);
    console_write(" writable_and_executable=");
    console_u64(wx.both);
    console_write("\n");
    void *heap = kmalloc(PAGE_SIZE);
    uint64_t flags = irq_save();
    bool text = probe((uintptr_t)hardening_test & ~(uintptr_t)(PAGE_SIZE - 1), true, false, false);
    bool rodata = probe((uintptr_t)hardening_rodata, true, false, false);
    bool data = heap && probe((uintptr_t)heap, false, true, false);
    bool ro = sealed_pages > 0 && probe((uintptr_t)&ro_probe, true, false, false) && ro_probe == 0x726f2d696e6974ULL;
    uint64_t sctlr_value;
    __asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr_value));
    bool pac_enabled = (sctlr_value >> 31) & 1, guarded = false;
#ifdef OUROS_BRANCH_PROTECTION
    guarded = branch_bti_supported();
#endif
    /* Without FEAT_FPAC, RET branches to the poisoned address instead. */
    bool pac_ok = pac_enabled &&
        probe_class(mmu_probe_pac, pac_fpac() ? 0x1c : 0x21, (uintptr_t)mmu_probe_pac_fault,
                    (uintptr_t)mmu_probe_pac_resume, !pac_fpac(), "forged return address");
    bool bti_ok = guarded &&
        probe_class(mmu_probe_bti, 0x0d, (uintptr_t)mmu_probe_bti_target, (uintptr_t)mmu_probe_bti_resume, false,
                    "branch to a non-landing pad");
    irq_restore(flags);
    (void)kfree(heap);
    uint64_t isar1, pfr1;
    __asm__ volatile("mrs %0, id_aa64isar1_el1; mrs %1, id_aa64pfr1_el1" : "=r"(isar1), "=r"(pfr1));
    bool pac = ((isar1 >> 4) & 0xf) || ((isar1 >> 8) & 0xf) || ((isar1 >> 24) & 0xf) || ((isar1 >> 28) & 0xf);
    bool bti = (pfr1 & 0xf) != 0;
    console_write("CPU PAC=");
    console_write(pac ? "available" : "absent");
    console_write(" BTI=");
    console_write(bti ? "available" : "absent");
#ifdef OUROS_BRANCH_PROTECTION
    console_write(" branch_protection=built PAC_key_A=");
    console_write(
        pac_enabled ? (pac_ok ? "enabled forged_return=faulted" : "enabled forged_return=NOT_PROTECTED") : "off");
    console_write(" BTI_text=");
    console_write(guarded ? (bti_ok ? "guarded bad_branch=faulted" : "guarded bad_branch=NOT_PROTECTED") : "off");
    console_write("\n");
#else
    console_write(" (kernel not built with branch protection)\n");
#endif
    console_write("ro_after_init pages=");
    console_u64(sealed_pages > 0 ? (unsigned)sealed_pages : 0);
    console_write(
        sealed_pages > 0 ? (ro ? " sealed, write faulted\n" : " sealed, write NOT PROTECTED\n")
                         : " not sealed in this build\n");
    console_write(
        !wx.both && text && rodata && data && (sealed_pages <= 0 || ro) && (!pac_enabled || pac_ok) &&
                (!guarded || bti_ok)
            ? "PASS: kernel W^X, text and read-only data writes and heap execution all faulted and were contained.\n"
            : "FAIL: kernel hardening check.\n");
}

bool mmu_command(const char *line)
{
    if (same(line, "hardentest")) {
        hardening_test();
        return true;
    }
    if (same(line, "cacheinfo")) {
        cache_info();
        return true;
    }
    if (same(line, "asidbench")) {
        asid_bench();
        return true;
    }
    if (same(line, "pantest")) {
        pan_test();
        return true;
    }
    if (same(line, "mmuinit")) {
        initialize();
        return true;
    }
    if (same(line, "mmuinfo")) {
        information();
        return true;
    }
    if (same(line, "mmutest")) {
        (void)mmu_test_permissions();
        return true;
    }
    return false;
}
