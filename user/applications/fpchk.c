/* EL0 FP/SIMD context check. Built without -mgeneral-regs-only.
 * 1. The first FP access must see a zeroed register file (no data from any
 *    earlier process or image).
 * 2. A process-specific pattern in V0..V31 and FPCR must survive repeated
 *    yields and timer preemption, including migration between CPUs when run
 *    under appmulti.
 * 3. Double-precision arithmetic must give the exact expected result. */
#include "user.h"

static void number(uint64_t n)
{
    char text[20];
    unsigned at = 0;
    do {
        text[at++] = (char)('0' + n % 10);
        n /= 10;
    } while (n);
    while (at) { (void)uos_write(text + --at, 1); }
}

/* Store V0..V31, FPCR and FPSR without touching them first. */
static void read_state(uint64_t out[66])
{
    __asm__ volatile(
        "stp q0, q1, [%0, #0]\n stp q2, q3, [%0, #32]\n stp q4, q5, [%0, #64]\n stp q6, q7, [%0, #96]\n"
        "stp q8, q9, [%0, #128]\n stp q10, q11, [%0, #160]\n stp q12, q13, [%0, #192]\n stp q14, q15, [%0, #224]\n"
        "stp q16, q17, [%0, #256]\n stp q18, q19, [%0, #288]\n stp q20, q21, [%0, #320]\n stp q22, q23, [%0, #352]\n"
        "stp q24, q25, [%0, #384]\n stp q26, q27, [%0, #416]\n stp q28, q29, [%0, #448]\n stp q30, q31, [%0, #480]\n"
        "mrs x9, fpcr\n str x9, [%0, #512]\n mrs x9, fpsr\n str x9, [%0, #520]\n" ::"r"(out)
        : "x9", "memory");
}

/* Load the pattern and FPCR, then yield and spin for 'rounds' rounds with
 * nothing but integer code between the load and the final store. With
 * migrate set, each round first sets this process's CPU affinity to masks[0]
 * or masks[1] in turn (UOS_SCHED_AFFINITY, SCHED_CONTROL 129), so the live
 * registers must move between CPUs (task 544). */
static void hold_pattern(
    const uint64_t in[64], uint64_t fpcr, uint64_t rounds, uint64_t spin, uint64_t out[66], uint64_t migrate,
    const uint64_t masks[2])
{
    __asm__ volatile(
        "ldp q0, q1, [%0, #0]\n ldp q2, q3, [%0, #32]\n ldp q4, q5, [%0, #64]\n ldp q6, q7, [%0, #96]\n"
        "ldp q8, q9, [%0, #128]\n ldp q10, q11, [%0, #160]\n ldp q12, q13, [%0, #192]\n ldp q14, q15, [%0, #224]\n"
        "ldp q16, q17, [%0, #256]\n ldp q18, q19, [%0, #288]\n ldp q20, q21, [%0, #320]\n ldp q22, q23, [%0, #352]\n"
        "ldp q24, q25, [%0, #384]\n ldp q26, q27, [%0, #416]\n ldp q28, q29, [%0, #448]\n ldp q30, q31, [%0, #480]\n"
        "msr fpcr, %2\n"
        "mov x9, %3\n"
        "1: cbz %5, 3f\n"
        "tst x9, #1\n ldr x2, [%6]\n ldr x10, [%6, #8]\n csel x2, x2, x10, eq\n"
        "mov x0, #1\n mov x1, #0\n mov x3, #0\n mov x8, #129\n svc #0\n" /* UOS_SCHED_AFFINITY */
        "3: mov x0, #0\n mov x1, #0\n mov x8, #2\n svc #0\n" /* UOS_SYS_YIELD */
        "mov x10, %4\n"
        "2: subs x10, x10, #1\n b.ne 2b\n"
        "subs x9, x9, #1\n b.ne 1b\n"
        "stp q0, q1, [%1, #0]\n stp q2, q3, [%1, #32]\n stp q4, q5, [%1, #64]\n stp q6, q7, [%1, #96]\n"
        "stp q8, q9, [%1, #128]\n stp q10, q11, [%1, #160]\n stp q12, q13, [%1, #192]\n stp q14, q15, [%1, #224]\n"
        "stp q16, q17, [%1, #256]\n stp q18, q19, [%1, #288]\n stp q20, q21, [%1, #320]\n stp q22, q23, [%1, #352]\n"
        "stp q24, q25, [%1, #384]\n stp q26, q27, [%1, #416]\n stp q28, q29, [%1, #448]\n stp q30, q31, [%1, #480]\n"
        "mrs x9, fpcr\n str x9, [%1, #512]\n"
        "msr fpcr, xzr\n" ::"r"(in),
        "r"(out), "r"(fpcr), "r"(rounds), "r"(spin), "r"(migrate), "r"(masks)
        : "x0", "x1", "x2", "x3", "x8", "x9", "x10", "cc", "memory", "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7",
          "v8", "v9", "v10", "v11", "v12", "v13", "v14", "v15", "v16", "v17", "v18", "v19", "v20", "v21", "v22", "v23",
          "v24", "v25", "v26", "v27", "v28", "v29", "v30", "v31");
}

int app_main(void)
{
    _Alignas(16) uint64_t state[66];
    /* Must run before any compiler-generated FP use: the trapped first
     * access hands this process a zeroed register file. */
    read_state(state);
    bool fresh = true;
    for (unsigned i = 0; i < 66; ++i) {
        if (state[i]) { fresh = false; }
    }
    uint64_t pid = (uint64_t)uos_getpid();
    /* Placement after read_state, so compiler FP use cannot spoil the
     * fresh-state check. With several CPUs online the hold alternates this
     * process between two other CPUs, so it ends on a CPU it did not start
     * on with the same live FP context (task 544). */
    struct uos_cpu_schedule before, after;
    bool placed = !uos_sched_control(UOS_SCHED_CPU_GET, 0, (uintptr_t)&before);
    unsigned online = placed ? (unsigned)__builtin_popcount(before.online) : 1;
    uint64_t migrate = placed && online >= 3 && before.online == (1u << online) - 1;
    _Alignas(16) uint64_t masks[2] = {0, 0};
    if (migrate) {
        masks[0] = 1ull << ((before.cpu + 1) % online);
        masks[1] = 1ull << ((before.cpu + 2) % online);
    }
    _Alignas(16) uint64_t pattern[64];
    for (unsigned i = 0; i < 64; ++i) {
        pattern[i] = (pid << 40) ^ ((uint64_t)i * 0x0101010101010101ULL) ^ 0x5a5a0000a5a5ULL;
    }
    /* Rounding mode in FPCR[23:22] differs between neighbouring PIDs. */
    uint64_t fpcr = (pid & 3) << 22;
    hold_pattern(pattern, fpcr, 48, 150000, state, migrate, masks);
    bool held = state[64] == fpcr;
    for (unsigned i = 0; i < 64; ++i) {
        if (state[i] != pattern[i]) { held = false; }
    }
    if (migrate) {
        /* Read the CPU while the last mask still pins it, then give the
         * whole CPU set back: after the reset the scheduler may move it
         * home again before a later query. */
        bool moved = !uos_sched_control(UOS_SCHED_CPU_GET, 0, (uintptr_t)&after) && after.cpu != before.cpu;
        bool reset = !uos_sched_control(UOS_SCHED_AFFINITY, 0, before.online);
        if (held && (!reset || !moved)) {
            uos_puts("FAIL: FP/SIMD migration did not move the process, registers intact pid=");
            number(pid);
            uos_puts("\n");
            return 1;
        }
        if (held) {
            uos_puts("FP/SIMD: live context migrated between CPUs from=");
            number(before.cpu);
            uos_puts(" to=");
            number(after.cpu);
            uos_puts(" pid=");
            number(pid);
            uos_puts("\n");
        }
    }
    volatile double scale = 0.5;
    double sum = 0;
    for (unsigned i = 0; i < 20000; ++i) { sum += (double)i * scale + (double)pid; }
    uint64_t expected = 99995000ULL + 20000ULL * pid;
    bool exact = (uint64_t)sum == expected && sum == (double)expected;
    if (fresh && held && exact) {
        uos_puts(
            "PASS: FP/SIMD fresh zero state, V0-V31 and FPCR preserved across 48 yields with preemption, exact double sum pid=");
        number(pid);
        uos_puts("\n");
        return 0;
    }
    uos_puts("FAIL: FP/SIMD fresh=");
    number(fresh);
    uos_puts(" held=");
    number(held);
    uos_puts(" exact=");
    number(exact);
    uos_puts("\n");
    return 1;
}
