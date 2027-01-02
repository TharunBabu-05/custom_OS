#include "virt.h"
#include "rv_hv.h"
#include "cpu.h"
#include "fpsimd.h"
#include "dt_property.h"
#include "platform_boot.h"
#include "mmu.h"
#include "task.h"
#include "irq.h"
#ifdef OUROS_RV64_SHARED_CORE
#include "network_worker.h"
#include "process.h"
#endif

extern void rv_vector(void);
extern char __text_end[], __bss_end[];
enum { KERNEL_CHUNKS = (RV_ARENA - RV_KERNEL) >> 21 };
static _Alignas(RV_PAGE) uint64_t root[512], ram[512], devices[512], kernel_pages[KERNEL_CHUNKS][512], uart_pages[512];
static _Alignas(RV_PAGE) uint64_t low_devices[512];
static volatile const uint32_t *rtc;
static unsigned ticks, uart_lock;
static uint64_t timebase_hz = 10000000;
static volatile uint8_t *const uart = (void *)RV_UART;
uint64_t rv_kernel_satp;
uint64_t timer_ticks(void) { return rv_time(); }
uint64_t timer_frequency(void) { return timebase_hz; }

bool mmu_enabled(void)
{
    uint64_t satp;
    __asm__ volatile("csrr %0,satp" : "=r"(satp));
    return (satp >> 60) == 8;
}

uint64_t rv_utc_seconds(void)
{
    if (!rtc) { return 0; }
    uint32_t low = rtc[0]; /* Reading low latches high. */
    uint32_t high = rtc[1];
    return ((uint64_t)high << 32 | low) / UINT64_C(1000000000);
}

uint64_t irq_save(void)
{
    uint64_t flags;
    __asm__ volatile("csrrci %0,sstatus,2" : "=r"(flags)::"memory");
    return flags;
}

void irq_restore(uint64_t flags)
{
    if (ARCH_IRQ_MASKED(flags)) {
        __asm__ volatile("csrci sstatus,2" ::: "memory");
    } else {
        __asm__ volatile("csrsi sstatus,2" ::: "memory");
    }
}

bool rv_console_poll(unsigned char *key)
{
    /* The receive interrupt and polling fallback consume the same UART FIFO.
     * Prevent the interrupt from draining it between LSR and RBR reads. */
    uint64_t status = irq_save();
    bool ready = rv_uart_input(key);
    if (!ready && (uart[5] & 1)) {
        *key = uart[0];
        ready = true;
    }
    irq_restore(status);
    return ready;
}

void rv_write(const char *text, size_t bytes)
{
    uint64_t status = irq_save();
    while (__atomic_exchange_n(&uart_lock, 1, __ATOMIC_ACQUIRE)) {}
    while (bytes--) {
        while (!(uart[5] & 32)) {}
        uart[0] = (unsigned char)*text++;
    }
    __atomic_store_n(&uart_lock, 0, __ATOMIC_RELEASE);
    irq_restore(status);
}

void rv_print(const char *text)
{
    size_t bytes = 0;
    while (text[bytes]) { ++bytes; }
    rv_write(text, bytes);
}

_Noreturn void rv_fail(const char *reason)
{
    rv_print("FAIL: ");
    rv_print(reason);
    rv_print("\n");
    (void)rv_sbi(0x53525354, 0, 0, 1, 0);
    for (;;) { __asm__ volatile("wfi"); }
}

void rv_init_hart(unsigned long interrupts)
{
    __asm__ volatile("csrw sscratch,zero; csrw stvec,%0; csrs sstatus,%1" ::"r"(rv_vector), "r"(0x2000UL) : "memory");
    rv_satp(rv_kernel_satp);
    __asm__ volatile("csrw sie,%0; csrsi sstatus,2" ::"r"(interrupts) : "memory");
}

static void arm_timer(uint64_t deadline)
{
    if (rv_sbi(0x54494d45, 0, deadline, 0, 0)) { rv_fail("SBI TIME"); }
}

static volatile bool irq_wait[RV_HARTS];

/* Called with SIE masked. WFI also wakes for a locally enabled pending IRQ
 * with SIE clear, so an IRQ arriving just before WFI is not lost. */
void rv_wait_irq(uint64_t deadline)
{
    unsigned hart = rv_hart();
    irq_wait[hart] = true;
    arm_timer(deadline);
    __asm__ volatile("wfi; csrsi sstatus,2; nop; csrci sstatus,2" ::: "memory");
    arm_timer(UINT64_MAX);
    irq_wait[hart] = false;
}

static struct exception_frame *user_frames[RV_HARTS];
#ifdef OUROS_RV64_SHARED_CORE
static struct {
    uint64_t sp, tp;
} broker_registers[RV_HARTS];
#endif

_Static_assert(offsetof(struct fp_state, fpsr) == RV_FP_FCSR, "RV64 FP state layout");

void fp_access(bool user)
{
    if (user) {
        __asm__ volatile("csrs sstatus,%0" ::"r"((uintptr_t)RV_SSTATUS_FS_INITIAL) : "memory");
    } else {
        __asm__ volatile("csrc sstatus,%0" ::"r"((uintptr_t)RV_SSTATUS_FS_MASK) : "memory");
    }
}

void fp_zero(void)
{
    static const struct fp_state zero;
    fp_load(&zero);
}

void arch_user_registers_save(uint64_t *sp, uint64_t *thread_pointer)
{
    unsigned hart = rv_hart();
    const struct exception_frame *frame = user_frames[hart];
#ifdef OUROS_RV64_SHARED_CORE
    *sp = frame ? frame->regs[RV_SP] : broker_registers[hart].sp;
    *thread_pointer = frame ? frame->regs[RV_TP] : broker_registers[hart].tp;
#else
    *sp = frame ? frame->regs[RV_SP] : 0;
    *thread_pointer = frame ? frame->regs[RV_TP] : 0;
#endif
}

void arch_user_registers_restore(uint64_t sp, uint64_t thread_pointer)
{
    unsigned hart = rv_hart();
    struct exception_frame *frame = user_frames[hart];
    if (frame) {
        frame->regs[RV_SP] = sp;
        frame->regs[RV_TP] = thread_pointer;
    }
#ifdef OUROS_RV64_SHARED_CORE
    else {
        broker_registers[hart].sp = sp;
        broker_registers[hart].tp = thread_pointer;
    }
#endif
}

static unsigned dispatch_trap(struct exception_frame *frame)
{
    uint64_t cause = arch_frame_syndrome(frame);
    if (cause >> 63) {
        switch ((unsigned)cause) {
            case 1: rv_ipi(rv_hart()); return 0;
            case 5:
                if (!arch_frame_to_user(frame) && irq_wait[rv_hart()]) {
                    arm_timer(UINT64_MAX);
                    return 0;
                }
#ifdef OUROS_RV64_SHARED_CORE
                if (irq_timer_running()) {
                    unsigned events = rv_shared_timer_interrupt();
                    if (arch_frame_to_user(frame) && !process_exception(frame, events, true)) {
                        rv_fail("shared process timer");
                    }
                    return 0;
                }
                ++ticks;
                arm_timer(ticks < 3 ? rv_time() + timer_frequency() / 100 : UINT64_MAX);
#else
                if (rv_runtime_active()) {
                    arm_timer(UINT64_MAX);
                    if (!arch_frame_to_user(frame)) { rv_fail("RV64 user timer interrupted supervisor"); }
                    return rv_runtime_trap(frame);
                }
                arm_timer(
                    __atomic_add_fetch(&ticks, 1, __ATOMIC_RELAXED) < 3 ? rv_time() + timer_frequency() / 100
                                                                        : UINT64_MAX);
#endif
                return 0;
            case 9: rv_plic_irq(rv_hart());
#ifdef OUROS_RV64_SHARED_CORE
                if (arch_frame_to_user(frame) && network_worker_kicked()) {
                    (void)process_exception(frame, IRQ_USER_WAKE, true);
                }
#endif
                return 0;
            default: rv_fail("unexpected supervisor interrupt");
        }
    }
    if (!arch_frame_to_user(frame)) { rv_fail("supervisor exception"); }
#ifdef OUROS_RV64_SHARED_CORE
    if (frame->scause == RV_CAUSE_USER_ECALL) { frame->sepc += 4; }
    if (process_exception(frame, 0, true)) { return 0; }
    if (frame->scause == RV_CAUSE_USER_ECALL) { frame->sepc -= 4; }
#else
    if (rv_runtime_active()) { return rv_runtime_trap(frame); }
#endif
    return rv_user_trap(frame);
}

static uint64_t read_trapped_instruction(const struct exception_frame *frame)
{
    if (frame->stval) { return frame->stval; }
    uint64_t pc = frame->sepc;
    if ((pc & 1) || !arch_user_page_accessible(pc, false)) { return 0; }
    uint64_t bits = arch_user_load8(pc) | ((uint64_t)arch_user_load8(pc + 1) << 8);
    if ((bits & 3) == 3) {
        if (!arch_user_page_accessible(pc + 2, false)) { return 0; }
        bits |= (uint64_t)arch_user_load8(pc + 2) << 16 | (uint64_t)arch_user_load8(pc + 3) << 24;
    }
    return bits;
}

unsigned rv_trap(struct exception_frame *frame)
{
    if (!arch_frame_to_user(frame)) { return dispatch_trap(frame); }
    if (rv_page_fault(frame->scause)) { frame->fault_pte = rv_active_leaf(frame->stval, &frame->fault_level); }
    if (frame->scause == RV_CAUSE_ILLEGAL && !(frame->sstatus & RV_SSTATUS_FS_MASK)) {
        frame->fault_instruction = read_trapped_instruction(frame);
    }
    unsigned hart = rv_hart();
    struct exception_frame *previous = user_frames[hart];
    user_frames[hart] = frame;
#ifdef OUROS_RV64_SHARED_CORE
    unsigned result = rv_shared_user_trap(frame) ? 0 : dispatch_trap(frame);
#else
    unsigned result = dispatch_trap(frame);
#endif
    user_frames[hart] = previous;
    return result;
}

static uint64_t table(const uint64_t *address) { return ((uintptr_t)address >> 12) << 10 | 1; }

static uint64_t leaf(uint64_t address, unsigned permissions) { return (address >> 12) << 10 | permissions | 0xc1; }

static struct task_context test_parent, test_child;
static _Alignas(16) unsigned char test_stack[4096];
static unsigned switch_count;

static void test_switch_entry(void)
{
    for (unsigned count = 1;; ++count) {
        switch_count = count;
        task_context_switch(&test_child, &test_parent);
    }
}

uint64_t task_context_selftest(unsigned rounds)
{
    test_child = (struct task_context){.sp = (uintptr_t)test_stack + sizeof(test_stack)};
    arch_task_context_entry(&test_child, (uintptr_t)test_switch_entry);
    switch_count = 0;
    for (unsigned i = 0; i < rounds; ++i) {
        task_context_switch(&test_parent, &test_child);
        if (switch_count != i + 1) { return 1; }
    }
    return 0;
}

static void boot_selftest(unsigned hart)
{
    uint64_t flags = irq_save(), nested = irq_save();
    bool masked = ARCH_IRQ_MASKED(nested) && !ARCH_IRQ_MASKED(flags);
    irq_restore(nested);
    bool switched = !task_context_selftest(1000);
    irq_restore(flags);
    uint64_t restored = irq_save();
    irq_restore(restored);
    if (!masked || ARCH_IRQ_MASKED(restored) || !switched || arch_address_space_current() != (uintptr_t)root) {
        rv_fail("RV64 architecture context switch");
    }
    rv_print("PASS: RV64 shared architecture context switched 1000 times\n");
    arm_timer(rv_time() + timer_frequency() / 100);
    rv_print("RV64 UART ready\n");
    static const unsigned char expected[] = "rx64";
    uint64_t deadline = rv_time() + 10 * timer_frequency();
    for (unsigned i = 0; i < sizeof(expected) - 1; ++i) {
        unsigned char key;
        while (!rv_uart_input(&key)) {
            if (rv_time() >= deadline) { rv_fail("UART IRQ input timeout"); }
        }
        if (key != expected[i]) { rv_fail("UART IRQ input mismatch"); }
    }
    while (__atomic_load_n(&ticks, __ATOMIC_RELAXED) < 3) {
        if (rv_time() >= deadline) { rv_fail("timer IRQ timeout"); }
    }
    rv_print("PASS: PLIC claimed and completed UART receive interrupts\n");
    rv_print("PASS: three SBI supervisor timer interrupts\n");
    if (!rv_hv_check()) { rv_fail("RV64 H-extension stage 2"); }
    rv_print("PASS: RV64 VS guest, Sv39x4 translation, ECALL and isolated guest faults\n");
    rv_user_init(root);
    rv_smp_run(hart);
    if (!rv_hv_smp_check()) { rv_fail("RV64 H multi-hart VS and VU guest"); }
    rv_print("PASS: RV64 H multi-hart VS ping-pong and VU-mode stage-1 guest\n");
}

static bool timer_probe(void)
{
    unsigned before = __atomic_load_n(&ticks, __ATOMIC_RELAXED);
    uint64_t start = rv_time();
    arm_timer(start + 10000);
    while (rv_time() - start < timer_frequency() / 2) {
        if (__atomic_load_n(&ticks, __ATOMIC_RELAXED) != before) {
            arm_timer(UINT64_MAX);
            return true;
        }
    }
    arm_timer(UINT64_MAX);
    return false;
}

static bool permissions_probe(void)
{
    unsigned last_text = (unsigned)(((uintptr_t)__text_end - 1 - RV_KERNEL) / RV_PAGE);
    unsigned last_bss = (unsigned)(((uintptr_t)__bss_end - 1 - RV_KERNEL) / RV_PAGE);
    return mmu_enabled() && (kernel_pages[last_text / 512][last_text % 512] & 31) == 11 &&
        (kernel_pages[last_bss / 512][last_bss % 512] & 31) == 7;
}

static void mark_hart(void *context) { *(unsigned *)context = rv_hart(); }

static enum platform_result ipi_probe(void)
{
    if (!rv_smp_ensure_worker(rv_hart())) { return PLATFORM_SKIP; }
    unsigned peer = rv_hart();
    if (!rv_smp_worker_start(mark_hart, &peer)) { return PLATFORM_FAIL; }
    rv_smp_worker_join();
    return peer != rv_hart() ? PLATFORM_PASS : PLATFORM_FAIL;
}

static void shutdown(void *context)
{
    (void)context;
    (void)rv_sbi(0x53525354, 0, 0, 0, 0);
}
const struct platform_ops rv_platform_ops = {rv_time, timer_probe, permissions_probe, ipi_probe, shutdown};

void rv_boot(unsigned long hart, const void *dtb)
{
    if (hart >= RV_HARTS) { rv_fail("unexpected boot hart"); }
    const unsigned char *frequency;
    uint32_t frequency_bytes;
    if (!dt_property(dtb, 0x200000, "/cpus", "timebase-frequency", &frequency, &frequency_bytes) ||
        frequency_bytes != 4) {
        rv_fail("missing firmware timebase-frequency");
    }
    timebase_hz = dt_cell(frequency);
    if (timebase_hz < 1000000 || timebase_hz % 1000000) { rv_fail("unsupported firmware timebase-frequency"); }
    rv_print("OurOS: RV64 supervisor entered via SBI\n");
    rv_print("Build commit=" OUROS_BUILD_COMMIT "\n");
    static const char test_args[] = "ouros.rv64.selftest=1";
    const unsigned char *args;
    uint32_t size;
    bool selftest = dt_property(dtb, 0x200000, "/chosen", "bootargs", &args, &size) && size == sizeof(test_args);
    for (unsigned i = 0; selftest && i < size; ++i) { selftest = args[i] == (unsigned char)test_args[i]; }
    struct memory_map map;
    if (!fdt_read_boot_memory(dtb, 0x200000, &map)) { rv_fail("RV64 firmware memory map"); }
    const struct memory_range arena = {RV_ARENA, RV_ARENA_BYTES};
    const struct platform_boot boot = {
        .profile = "rv64-qemu-virt",
        .firmware = "sbi",
        .console_bus = "mmio",
        .console_address = RV_UART,
        .media = "virtio-mmio",
        .table_kind = "fdt",
        .table = {(uintptr_t)dtb, map.dtb_size},
        .memory = &map};
    if (!memory_reserve(&map, RV_KERNEL, (uintptr_t)__bss_end - RV_KERNEL, "kernel/BSS/stack") ||
        !platform_boot_arena(&boot, arena)) {
        rv_fail("RV64 runtime arena overlaps reserved RAM or falls outside RAM");
    }
    platform_boot_report(rv_print, &boot);
    platform_device_report(rv_print, "mmio", RV_UART, 0, 0x16550, "ns16550");
    root[0] = table(devices);
    root[2] = table(ram);
    static const char rtc_compat[] = "google,goldfish-rtc";
    if (dt_property(dtb, 0x200000, "/soc/rtc@101000", "compatible", &args, &size) && size == sizeof(rtc_compat)) {
        bool compatible = true;
        for (unsigned i = 0; i < size; ++i) { compatible &= args[i] == (unsigned char)rtc_compat[i]; }
        if (compatible) {
            devices[0] = table(low_devices);
            low_devices[0x101000 / RV_PAGE] = leaf(0x101000, 2);
            rtc = (const void *)0x101000;
        }
    }
    devices[RV_PLIC >> 21] = leaf(RV_PLIC, 6);
    devices[(RV_PLIC >> 21) + 1] = leaf(RV_PLIC + (1UL << 21), 6);
    devices[RV_UART >> 21] = table(uart_pages);
    uart_pages[0] = leaf(RV_UART, 6);
    for (unsigned i = 0; i < KERNEL_CHUNKS; ++i) { ram[((RV_KERNEL >> 21) & 511) + i] = table(kernel_pages[i]); }
    for (unsigned i = 1; i <= 8; ++i) { uart_pages[i] = leaf(RV_UART + i * RV_PAGE, 6); }
    for (uintptr_t address = RV_KERNEL; address < (uintptr_t)__bss_end; address += RV_PAGE) {
        unsigned page = (unsigned)((address - RV_KERNEL) / RV_PAGE);
        kernel_pages[page / 512][page % 512] = leaf(address, address < (uintptr_t)__text_end ? 10 : 6);
    }
#ifdef OUROS_RV64_SHARED_CORE
    _Static_assert(TASK_GUARD_BYTES == RV_PAGE, "RV64 task stack guard size");
    for (unsigned i = 0; i < TASK_STACK_COUNT; ++i) {
        unsigned guard = ((uintptr_t)task_stacks[i] - RV_KERNEL) / RV_PAGE;
        kernel_pages[guard / 512][guard % 512] = 0;
    }
#endif
    for (uint64_t address = RV_ARENA; address < RV_ARENA + RV_ARENA_BYTES; address += 1UL << 21) {
        ram[(address >> 21) & 511] = leaf(address, 6);
    }
    rv_kernel_satp = UINT64_C(8) << 60 | ((uintptr_t)root >> 12);
    rv_init_hart(RV_SIP_SOFT | RV_SIP_TIMER | RV_SIP_EXTERNAL);
    rv_smp_register_hart();
    rv_print("PASS: Sv39 enabled, UART accessible\n");
    rv_plic_uart_init((unsigned)hart);
    if (selftest) { boot_selftest((unsigned)hart); }
#ifdef OUROS_RV64_SHARED_CORE
    rv_shared_boot(&boot, &arena);
#else
    rv_runtime_boot(root, &boot, &arena);
#endif
    platform_shutdown(rv_print, rv_platform_ops.shutdown, NULL);
    for (;;) { __asm__ volatile("wfi"); }
}
