/* Boot-CPU EL1 tasks with guarded stacks and optional timer preemption. */
#include "task.h"
#include "irq.h"
#include "cpu.h"
#include "smp_lock.h"
#include "mmu.h"
#include "heap.h"
#include "memory.h"
#include "console.h"
#include "kfile.h"
#include "vfs.h"
#include "smp.h"
#include "hardening.h"
#include "flight.h"
_Alignas(4096) unsigned char task_stacks[TASK_STACK_COUNT][TASK_STACK_STRIDE];
static struct task_queue queue = {.current = -1};
static struct task_context contexts[TASK_LIMIT], monitor;
static inline void switch_context(struct task_context *from, struct task_context *to)
{
    if (flight_active()) {
        uint64_t previous = from == &monitor ? 0 : (uint64_t)(from - contexts) + 1;
        uint64_t next = to == &monitor ? 0 : (uint64_t)(to - contexts) + 1;
        flight_record(FLIGHT_KERNEL_SWITCH, timer_ticks(), previous, next, 0);
    }
    task_context_switch(from, to);
}
#ifdef OUROS_DEBUG_MEMORY
void task_seed_guard(struct task_context *context)
{
    context->guard = hardening_guard();
    context->guard_address = (uintptr_t)&context->guard;
}
#endif
static bool attempted, active, failed;
static bool preempting;
static struct {
    unsigned count;
    bool pending;
} preempt_cpu[SMP_WORKER_LIMIT + 1];
static uint64_t task_preemptions, task_deferred;
static bool compute_running;
static uint64_t compute_flags, compute_preemptions;
static void (*compute_run)(void *);
static void *compute_argument;
static struct task_mutex *held_mutexes, *mutex_waits[TASK_LIMIT];
static struct task_mutex test_mutex;
static volatile unsigned probe_stage;
static uint64_t initial_irq, started, elapsed;
static unsigned completed[TASK_LIMIT], checks[TASK_LIMIT], trace[128], trace_count, highwater[TASK_LIMIT];
static uint64_t run_count;
static uint64_t private_irqs;
static bool io_mode;
static uint64_t io_handles[TASK_LIMIT], io_shared[TASK_LIMIT];
static unsigned auto_closed;
static void *owned[TASK_LIMIT];
static const char *const io_paths[] = {"/tmp/.task-io/a", "/tmp/.task-io/b", "/tmp/.task-io/c"};
static uint64_t owner_for(unsigned id) { return run_count * 8 + id + 2; }
uint64_t task_file_owner(void)
{ return active && queue.current >= 0 && queue.current < TASK_LIMIT ? owner_for((unsigned)queue.current) : 1; }
extern uint64_t irq_test_registers(uint64_t duration_ticks);
static uintptr_t bottom(unsigned id) { return (uintptr_t)task_stacks[id] + TASK_GUARD_BYTES; }
static uintptr_t top(unsigned id) { return (uintptr_t)task_stacks[id] + TASK_STACK_STRIDE; }
static void clean(void *p, size_t n)
{
    volatile unsigned char *d = p;
    while (n--) { *d++ = 0; }
}
static void broken(void) __attribute__((noreturn));
static void broken(void)
{
    irq_fatal_stop();
    console_write("FATAL: task context/stack ownership failed. CPU halted.\n");
    cpu_halt();
    for (;;) {}
}
static bool stack_ok(unsigned id, bool saved)
{
    const unsigned char *p = (const unsigned char *)bottom(id);
    for (unsigned i = 0; i < 64; ++i) {
        if (p[i] != 0x6d) { return false; }
    }
    uintptr_t sp = contexts[id].sp;
    return !saved || (!(sp & 15) && sp >= bottom(id) + 64 && sp <= top(id));
}

void task_timer_preempt(void)
{
    if (smp_current_worker() || (!compute_running && (!active || !preempting || queue.current < 0))) { return; }
    unsigned cpu = smp_current_slot();
    if (preempt_cpu[cpu].count) {
        preempt_cpu[cpu].pending = true;
        ++task_deferred;
        return;
    }
    preempt_cpu[cpu].pending = false;
    if (compute_running) {
        if (!stack_ok(0, false)) { broken(); }
        ++compute_preemptions;
        flight_preempt(true);
        switch_context(&contexts[0], &monitor);
        return;
    }
    unsigned id = (unsigned)queue.current;
    if (!stack_ok(id, false)) { broken(); }
    queue.tasks[id].status = TASK_READY;
    queue.current = -1;
    ++task_preemptions;
    flight_preempt(true);
    /* The IRQ frame stays on this task's stack. Return through the vector
     * epilogue only when the monitor dispatches this same task again. */
    switch_context(&contexts[id], &monitor);
    if (queue.current != (int)id) { broken(); }
}

static void compute_entry(void)
{
    irq_restore(compute_flags);
    compute_run(compute_argument);
    (void)irq_save();
    compute_run = NULL;
    compute_argument = NULL;
    switch_context(&contexts[0], &monitor);
    broken();
}

bool task_compute_step(void (*run)(void *), void *argument, uint64_t flags)
{
    if (active || compute_running || smp_current_worker() || !run || !argument || ARCH_IRQ_MASKED(flags)) { broken(); }
    if (!compute_run) {
        unsigned char *guard = (void *)bottom(0);
        for (unsigned i = 0; i < 64; ++i) { guard[i] = 0x6d; }
        contexts[0] = (struct task_context){.sp = top(0)};
#ifdef OUROS_DEBUG_MEMORY
        task_seed_guard(&contexts[0]);
#endif
        arch_task_context_entry(&contexts[0], (uintptr_t)compute_entry);
        compute_flags = flags;
        compute_run = run;
        compute_argument = argument;
    } else if (compute_run != run || compute_argument != argument) {
        broken();
    }
    compute_running = true;
    switch_context(&monitor, &contexts[0]);
    compute_running = false;
    if (!stack_ok(0, true)) { broken(); }
    return !compute_run;
}

void task_compute_cancel(const void *argument)
{
    if (argument && compute_argument == argument) {
        if (compute_running) { broken(); }
        compute_run = NULL;
        compute_argument = NULL;
        contexts[0] = (struct task_context){0};
    }
}

void task_preempt_disable(void)
{
    uint64_t flags = irq_save();
    unsigned cpu = smp_current_slot();
    if (++preempt_cpu[cpu].count == 0) { broken(); }
    irq_restore(flags);
}

void task_preempt_enable(void)
{
    uint64_t flags = irq_save();
    unsigned cpu = smp_current_slot();
    if (!preempt_cpu[cpu].count) { broken(); }
    if (!--preempt_cpu[cpu].count && preempt_cpu[cpu].pending) { task_timer_preempt(); }
    irq_restore(flags);
}
static bool suspend(enum task_result r, int id, uint64_t flags)
{
    if (r != TASK_OK) {
        irq_restore(flags);
        return false;
    }
    if (!stack_ok((unsigned)id, false)) { broken(); }
    switch_context(&contexts[id], &monitor);
    /* Resumed on the same task's stack; flags is part of that stack frame. */
    if (queue.current != id || queue.tasks[id].status != TASK_RUNNING) { broken(); }
    irq_restore(flags);
    return true;
}
bool task_yield(void)
{
    uint64_t flags = irq_save();
    int id = queue.current;
    if (!active || id < 0 || id >= TASK_LIMIT || smp_current_worker() || !smp_lock_may_block(SMP_LOCK_BOOT) ||
        preempt_cpu[smp_current_slot()].count) {
        irq_restore(flags);
        return false;
    }
    return suspend(task_yield_policy(&queue), id, flags);
}

static void mutex_priorities(void)
{
    for (unsigned i = 0; i < TASK_LIMIT; ++i) { queue.tasks[i].effective = queue.tasks[i].priority; }
    for (unsigned pass = 0; pass < TASK_LIMIT; ++pass) {
        for (unsigned i = 0; i < TASK_LIMIT; ++i) {
            const struct task_mutex *lock = mutex_waits[i];
            if (lock && lock->owner && queue.tasks[lock->owner - 1].effective < queue.tasks[i].effective) {
                queue.tasks[lock->owner - 1].effective = queue.tasks[i].effective;
            }
        }
    }
}

bool task_mutex_lock(struct task_mutex *lock)
{
    uint64_t flags = irq_save();
    int id = queue.current;
    if (!lock || !active || id < 0 || smp_current_worker() || preempt_cpu[smp_current_slot()].count) {
        irq_restore(flags);
        return false;
    }
    if (!lock->owner) {
        lock->owner = (unsigned)id + 1;
        lock->next = held_mutexes;
        held_mutexes = lock;
        irq_restore(flags);
        return true;
    }
    if (!smp_lock_may_block(SMP_LOCK_BOOT)) {
        irq_restore(flags);
        return false;
    }
    for (const struct task_mutex *dependency = lock; dependency && dependency->owner;
         dependency = mutex_waits[dependency->owner - 1]) {
        if (dependency->owner == (unsigned)id + 1) {
            irq_restore(flags);
            return false;
        }
    }
    mutex_waits[id] = lock;
    queue.tasks[id].status = TASK_MUTEX_WAIT;
    queue.current = -1;
    mutex_priorities();
    return suspend(TASK_OK, id, flags);
}

static void mutex_release(struct task_mutex *lock)
{
    int next = -1;
    for (unsigned i = 0; i < TASK_LIMIT; ++i) {
        if (mutex_waits[i] != lock) { continue; }
        if (next < 0 || queue.tasks[i].effective > queue.tasks[next].effective) { next = (int)i; }
    }
    if (next >= 0) {
        mutex_waits[next] = NULL;
        lock->owner = (unsigned)next + 1;
        queue.tasks[next].status = TASK_READY;
    } else {
        struct task_mutex **link = &held_mutexes;
        while (*link != lock) { link = &(*link)->next; }
        *link = lock->next;
        *lock = (struct task_mutex){0};
    }
    mutex_priorities();
}

bool task_mutex_unlock(struct task_mutex *lock)
{
    uint64_t flags = irq_save();
    bool owned =
        active && queue.current >= 0 && !smp_current_worker() && lock && lock->owner == (unsigned)queue.current + 1;
    if (owned) { mutex_release(lock); }
    irq_restore(flags);
    return owned;
}
bool task_sleep_ms(unsigned ms)
{
    if (!ms) { return task_yield(); }
    uint64_t flags = irq_save();
    int id = queue.current;
    uint64_t frequency = timer_frequency();
    if (!active || id < 0 || id >= TASK_LIMIT || smp_current_worker() || preempt_cpu[smp_current_slot()].count ||
        !smp_lock_may_block(SMP_LOCK_BOOT) || ms > 60000 || frequency > (UINT64_MAX - 999) / ms) {
        irq_restore(flags);
        return false;
    }
    uint64_t delay = (frequency * ms + 999) / 1000;
    if (!delay) {
        irq_restore(flags);
        return false;
    }
    return suspend(task_sleep_policy(&queue, timer_ticks(), delay), id, flags);
}
void task_exit(int code)
{
    (void)irq_save();
    int id = queue.current;
    if (!active || id < 0 || id >= TASK_LIMIT || smp_current_worker() || preempt_cpu[smp_current_slot()].count ||
        !stack_ok((unsigned)id, false)) {
        broken();
    }
    for (struct task_mutex *lock = held_mutexes; lock;) {
        struct task_mutex *next = lock->next;
        if (lock->owner == (unsigned)id + 1) { mutex_release(lock); }
        lock = next;
    }
    auto_closed += kfile_close_owner(owner_for((unsigned)id));
    if (task_exit_policy(&queue, code) != TASK_OK) { broken(); }
    switch_context(&contexts[id], &monitor);
    broken();
}
static void worker(unsigned id)
{
    /* Each task owns live heap data and stack locals across every suspension. */
    unsigned char local[512];
    for (unsigned j = 0; j < sizeof(local); ++j) { local[j] = (unsigned char)(id * 41 + j); }
    task_preempt_disable();
    unsigned char *buffer = kmalloc(17 + id * 32);
    size_t capacity = buffer ? heap_usable_size(buffer) : 0;
    task_preempt_enable();
    if (!buffer) { task_exit(1); }
    owned[id] = buffer;
    for (size_t j = 0; j < capacity; ++j) { buffer[j] = (unsigned char)(id + j + 3); }
    if (preempting && id == 0) {
        task_preempt_disable();
        bool good = !task_mutex_lock(&test_mutex) && !task_yield() && !task_sleep_ms(1);
        task_preempt_enable();
        good = task_mutex_lock(&test_mutex) && good;
        probe_stage = 1;
        /* Wait for the high-priority contender to block using the timer. */
        uint64_t end = timer_ticks() + timer_frequency() / 2;
        while (queue.tasks[0].effective != 4 && timer_ticks() < end) { __asm__ volatile("" ::: "memory"); }
        good = queue.tasks[0].effective == 4 && task_mutex_unlock(&test_mutex) && good;
        task_preempt_disable();
        task_preempt_disable();
        uint64_t before = task_preemptions;
        good = irq_test_registers(timer_frequency() / 32) == 0 && good;
        task_preempt_enable();
        good = task_preemptions == before && preempt_cpu[smp_current_slot()].pending && good;
        task_preempt_enable();
        if (!good) { task_exit(3); }
    } else if (preempting && id == 1) {
        while (!probe_stage) {
            if (!task_yield()) { task_exit(4); }
        }
        uint64_t flags = irq_save();
        queue.tasks[id].priority = 4;
        mutex_priorities();
        irq_restore(flags);
        if (!task_mutex_lock(&test_mutex) || !task_mutex_unlock(&test_mutex)) { task_exit(4); }
        flags = irq_save();
        queue.tasks[id].priority = 0;
        mutex_priorities();
        irq_restore(flags);
    }
    bool good = task_context_selftest(12) == 0;
    if (io_mode) {
        uint64_t owner = task_file_owner();
        good =
            kfile_open(owner, "/", io_paths[id], KFILE_READ | KFILE_WRITE | KFILE_CREATE, &io_handles[id]) == FS_OK &&
            good;
        good = kfile_open(owner, "/", "/tmp/.task-io/shared", KFILE_READ, &io_shared[id]) == FS_OK && good;
    }
    if (id == 0) {
        /* Force asynchronous IRQ entry/return while this private task stack
         * is live, in addition to the procedure-call yield register test. */
        uint64_t before = irq_timer_delivered();
        good = irq_test_registers(timer_frequency() / 40) == 0 && good;
        private_irqs = irq_timer_delivered() - before;
        if (!private_irqs) { good = false; }
    }
    for (unsigned n = 0; n < 8 && good; ++n) {
        for (unsigned j = 0; j < sizeof(local); ++j) {
            if (local[j] != (unsigned char)(id * 41 + j)) { good = false; }
        }
        for (size_t j = 0; j < capacity; ++j) {
            if (buffer[j] != (unsigned char)(id + j + 3)) { good = false; }
        }
        if (!good) { break; }
        task_preempt_disable();
        ++checks[id];
        if (trace_count < sizeof(trace) / sizeof(trace[0])) { trace[trace_count++] = id; }
        task_preempt_enable();
        if (io_mode) {
            uint64_t owner = task_file_owner();
            unsigned char c = (unsigned char)('a' + id + n), readback[8];
            size_t bytes;
            uint32_t at;
            good = kfile_write(owner, io_handles[id], &c, 1, &bytes) == FS_OK && bytes == 1;
            good = kfile_seek(owner, io_handles[id], 0, KFILE_SET, &at) == FS_OK && good;
            good = kfile_read(owner, io_handles[id], readback, n + 1, &bytes) == FS_OK && bytes == n + 1 && good;
            for (unsigned j = 0; j <= n && good; ++j) {
                if (readback[j] != (unsigned char)('a' + id + j)) { good = false; }
            }
            good = kfile_read(owner, io_shared[id], readback, 1, &bytes) == FS_OK && bytes == 1 &&
                readback[0] == (unsigned char)"shared-io"[n] && good;
            good = vfs_write(io_paths[id], "blocked", 7) == FS_BUSY && good;
            if (!good) { break; }
        }
        ++completed[id];
        if (!task_yield()) {
            good = false;
            break;
        }
        if (io_mode) {
            size_t bytes;
            unsigned char c;
            if (kfile_read(task_file_owner(), io_handles[(id + 1) % 3], &c, 1, &bytes) != FS_BAD_HANDLE || bytes) {
                good = false;
            }
        }
        if (!(n & 1)) {
            uint64_t before = timer_ticks();
            if (!task_sleep_ms(10 + id * 10) || timer_ticks() - before < timer_frequency() * (10 + id * 10) / 1000) {
                good = false;
            }
        }
    }
    task_preempt_disable();
    if (!kfree(buffer)) {
        good = false;
    } else {
        owned[id] = NULL;
    }
    task_preempt_enable();
    clean(local, sizeof(local));
    if (!good || id == 2) { task_exit(good ? 0 : 2); } /* explicit exit as well as implicit return */
}
static void entry(void)
{
    int id = queue.current;
    if (!active || id < 0 || id >= TASK_LIMIT) { broken(); }
    irq_restore(initial_irq);
    worker((unsigned)id);
    task_exit(0);
}
static void information(void)
{
    console_write(preempting ? "Kernel tasks: preemptible EL1; " : "Kernel tasks: cooperative EL1; ");
    console_write(active ? "active" : "monitor owns CPU");
    console_write(" runs=");
    console_u64(run_count);
    console_write(" last_result=");
    console_write(!attempted ? "not-run" : failed ? "failed" : "passed");
    console_write("\nswitches=");
    console_u64(queue.switches);
    console_write(" elapsed_counter_ticks=");
    console_u64(elapsed);
    console_write(" private_stack_timer_irqs=");
    console_u64(private_irqs);
    console_write(" stack_bytes=16384/task; guard_bytes=4096; limit=4\n");
    for (unsigned i = 0; i < TASK_LIMIT; ++i) {
        const struct task_record *t = &queue.tasks[i];
        if (t->status == TASK_UNUSED) { continue; }
        console_write("task=");
        console_u64(i);
        console_write(" state=");
        console_write(task_status_text(t->status));
        console_write(" dispatches=");
        console_u64(t->dispatches);
        console_write(" yields=");
        console_u64(t->yields);
        console_write(" sleeps=");
        console_u64(t->sleeps);
        console_write(" wakes=");
        console_u64(t->wakes);
        console_write(" completed=");
        console_u64(completed[i]);
        console_write(" stack_touched_bytes=");
        console_u64(highwater[i]);
        console_write(" exit=");
        console_write(t->exit_code == 0 ? "0" : "error");
        console_write("\n");
    }
    console_write("EL1 timer preemptions=");
    console_u64(task_preemptions);
    console_write(" deferred=");
    console_u64(task_deferred);
    console_write("\n");
    console_write("EL1 compute preemptions=");
    console_u64(compute_preemptions);
    console_write("\n");
}
static void test_compute(void *argument)
{
    uint64_t *register_errors = argument;
    unsigned cpu = smp_current_slot();
    task_preempt_disable();
    uint64_t before = compute_preemptions;
    *register_errors = irq_test_registers(timer_frequency() / 32);
    if (compute_preemptions != before || !preempt_cpu[cpu].pending) { ++*register_errors; }
    task_preempt_enable();
    if (compute_preemptions == before || preempt_cpu[cpu].pending) { ++*register_errors; }
}

static void run_test(bool files, bool preempt)
{
    if (active) {
        console_write("Task test already running.\n");
        return;
    }
    if (run_count >= (1ULL << 59) - 2 || (files && kfile_count() > KFILE_LIMIT - 6)) {
        console_write("Task test refused: owner identity or file capacity exhausted.\n");
        return;
    }
    if (!mmu_enabled() || !irq_timer_running() || !mmu_dma_compatible() || !heap_check()) {
        console_write("Task test refused: run mmuinit, irqinit and timerstart first.\n");
        return;
    }
    uint64_t flags = irq_save();
    if (ARCH_IRQ_MASKED(flags)) {
        console_write("Task test refused: CPU IRQs must be unmasked.\n");
        return;
    }
    for (unsigned i = 0; i < TASK_LIMIT; ++i) {
        if (mmu_dma_buffer((uintptr_t)task_stacks[i], TASK_GUARD_BYTES) ||
            !mmu_dma_buffer(bottom(i), TASK_STACK_BYTES)) {
            irq_restore(flags);
            console_write("Task test refused: stack guard/RW mappings missing.\n");
            return;
        }
    }
    if (preempt) {
        uint64_t errors = 0, before = compute_preemptions;
        unsigned slices = 0;
        while (!task_compute_step(test_compute, &errors, flags) && ++slices < 64) {}
        if (errors || !slices || compute_preemptions == before || compute_run) {
            task_compute_cancel(&errors);
            irq_restore(flags);
            console_write("FAIL: resumable EL1 computation; inspect taskinfo.\n");
            return;
        }
    }
    char scratch_path[RAMFS_PATH_MAX];
    bool directory;
    if (files && vfs_resolve("/", "/tmp/.task-io", scratch_path, &directory) != FS_NOT_FOUND) {
        irq_restore(flags);
        console_write("Task I/O test refused: /tmp/.task-io already exists.\n");
        return;
    }
    struct page_stats pages = pages_stats();
    struct heap_stats heap = heap_get_stats();
    unsigned handles = kfile_count();
    if (files) {
        enum fs_result r = vfs_mkdir("/tmp/.task-io");
        if (r == FS_OK) { r = vfs_write("/tmp/.task-io/shared", "shared-io", 9); }
        if (r != FS_OK) {
            (void)vfs_remove("/tmp/.task-io/shared", false);
            (void)vfs_remove("/tmp/.task-io", true);
            irq_restore(flags);
            console_write("FAIL: task-I/O scratch preparation.\n");
            return;
        }
    }
    task_queue_init(&queue);
    trace_count = 0;
    private_irqs = 0;
    failed = false;
    initial_irq = flags;
    io_mode = files;
    auto_closed = 0;
    preempting = preempt;
    task_preemptions = task_deferred = 0;
    probe_stage = 0;
    for (unsigned i = 0; i < TASK_LIMIT; ++i) {
        contexts[i] = (struct task_context){0};
        owned[i] = NULL;
        completed[i] = checks[i] = highwater[i] = 0;
        io_handles[i] = io_shared[i] = 0;
        if (i != NETWORK_STACK_SLOT) {
            unsigned char *p = (unsigned char *)bottom(i);
            for (unsigned j = 0; j < TASK_STACK_BYTES; ++j) { p[j] = j < 64 ? 0x6d : 0xa5; }
        }
    }
    for (unsigned i = 0; i < 3; ++i) {
        unsigned id;
        if (task_add(&queue, &id) != TASK_OK || id != i) { broken(); }
        contexts[i].sp = top(i);
        arch_task_context_entry(&contexts[i], (uintptr_t)entry);
    }
#ifdef OUROS_DEBUG_MEMORY
    for (unsigned i = 0; i < 3; ++i) { task_seed_guard(&contexts[i]); }
#endif
    attempted = active = true;
    ++run_count;
    started = timer_ticks();
    irq_restore(flags);
    console_write(
        preempt ? "Starting three preemptible EL1 tasks.\n"
                : "Starting three cooperative tasks with private guarded stacks, heap buffers and timed sleeps.\n");
    for (unsigned spins = 0; spins < 20000000; ++spins) {
        flags = irq_save();
        uint64_t now = timer_ticks();
        if (!irq_timer_running() || now - started > timer_frequency() * 5) {
            task_cancel_all(&queue);
            failed = true;
            irq_restore(flags);
            break;
        }
        int id = task_pick(&queue, now);
        if (id < 0) {
            bool done = task_queue_done(&queue);
            irq_restore(flags);
            if (done) { break; }
            continue;
        }
        if (!stack_ok((unsigned)id, true)) { broken(); }
        switch_context(&monitor, &contexts[id]);
        if (queue.current != -1 || !stack_ok((unsigned)id, true)) { broken(); }
        irq_restore(flags);
    }
    flags = irq_save();
    elapsed = timer_ticks() - started;
    if (!task_queue_done(&queue)) {
        task_cancel_all(&queue);
        failed = true;
    }
    for (unsigned i = 0; i < 3; ++i) {
        const struct task_record *t = &queue.tasks[i];
        if (t->status != TASK_EXITED || t->exit_code || completed[i] != 8 || checks[i] != 8 || t->sleeps != 4 ||
            t->wakes != 4 || !stack_ok(i, true)) {
            failed = true;
        }
        unsigned char *p = (unsigned char *)bottom(i);
        unsigned first = 64;
        while (first < TASK_STACK_BYTES && p[first] == 0xa5) { ++first; }
        highwater[i] = TASK_STACK_BYTES - first;
    }
    /* The initial yield-only register loops must round-robin fairly. */
    if (trace_count != 24 || (!preempt && (trace[0] != 0 || trace[1] != 1 || trace[2] != 2)) ||
        (preempt && (!task_preemptions || !task_deferred))) {
        failed = true;
    }
    active = false;
    while (held_mutexes) {
        struct task_mutex *lock = held_mutexes;
        held_mutexes = lock->next;
        *lock = (struct task_mutex){0};
    }
    for (unsigned i = 0; i < TASK_LIMIT; ++i) { mutex_waits[i] = NULL; }
    for (unsigned i = 0; i < TASK_LIMIT; ++i) { auto_closed += kfile_close_owner(owner_for(i)); }
    if (files) {
        if (auto_closed != 6) { failed = true; }
        for (unsigned i = 0; i < 3; ++i) {
            unsigned char bytes[8];
            size_t count = 0;
            if (vfs_read(io_paths[i], 0, bytes, sizeof(bytes), &count) != FS_OK || count != 8) { failed = true; }
            for (unsigned n = 0; n < count; ++n) {
                if (bytes[n] != (unsigned char)('a' + i + n)) { failed = true; }
            }
            if (kfile_read(owner_for(i), io_handles[i], bytes, 1, &count) != FS_BAD_HANDLE) { failed = true; }
            if (vfs_remove(io_paths[i], false) != FS_OK) { failed = true; }
        }
        if (vfs_remove("/tmp/.task-io/shared", false) != FS_OK || vfs_remove("/tmp/.task-io", true) != FS_OK) {
            failed = true;
        }
        if (kfile_count() != handles) { failed = true; }
    }
    for (unsigned i = 0; i < TASK_LIMIT; ++i) {
        if (owned[i]) {
            if (!kfree(owned[i])) { failed = true; }
            owned[i] = NULL;
        }
    }
    struct page_stats after = pages_stats();
    struct heap_stats final = heap_get_stats();
    if (!heap_check() || final.objects != heap.objects || final.pages != heap.pages ||
        final.capacity_bytes != heap.capacity_bytes || pages.allocated_pages != after.allocated_pages ||
        pages.free_pages != after.free_pages) {
        failed = true;
    }
    for (unsigned i = 0; i < NETWORK_STACK_SLOT; ++i) {
        clean((void *)bottom(i), TASK_STACK_BYTES);
        contexts[i] = (struct task_context){0};
    }
    irq_restore(flags);
    if (preempt) {
        console_write(
            failed
                ? "FAIL: EL1 preemption or mutex test; inspect taskinfo.\n"
                : "PASS: timer preemption preserved EL1 registers and stacks, nested guards deferred preemption, and a mutex donated priority.\n");
    } else {
        console_write(
            failed
                ? "FAIL: cooperative task test; inspect taskinfo.\n"
                : "PASS: three guarded kernel tasks yielded/slept/exited; callee registers/stack/heap data preserved; PMM/heap counts restored.\n");
    }
    if (files) {
        console_write(
            failed
                ? "FAIL: cooperative task file I/O.\n"
                : "PASS: three tasks kept independent owned file cursors across yields/sleeps; foreign access rejected, six handles auto-closed and memory restored.\n");
    }
}
static bool same(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}
bool task_command(const char *line)
{
    if (same(line, "schedtest")) {
        run_test(false, false);
        return true;
    }
    if (same(line, "taskiotest")) {
        run_test(true, false);
        return true;
    }
    if (same(line, "preempttest")) {
        run_test(false, true);
        return true;
    }
    if (same(line, "taskinfo")) {
        information();
        return true;
    }
    return false;
}
