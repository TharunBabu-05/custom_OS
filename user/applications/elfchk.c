#include "user.h"
#include "elf_app.h"

static const unsigned char readonly_byte = 0x39;
/* A valid return instruction lets the test distinguish an NX fault from
 * an invalid instruction if the data page accidentally becomes executable. */
static volatile uint32_t initialized_word = 0xd65f03c0u;
static volatile unsigned char file_bytes[33 * 1024 + 1] = {[0] = 0x51, [33 * 1024] = 0xa6};
static volatile unsigned char zero_bytes[8 * 1024 + 256];

static bool initial_state(void)
{
    if (*(const volatile unsigned char *)&readonly_byte != 0x39 || initialized_word != 0xd65f03c0u ||
        file_bytes[0] != 0x51 || file_bytes[32 * 1024] || file_bytes[33 * 1024] != 0xa6) {
        return false;
    }
    for (size_t i = 0; i < sizeof(zero_bytes); ++i) {
        if (zero_bytes[i]) { return false; }
    }
    return true;
}

static bool change_state(void)
{
    initialized_word = 0x67546321;
    for (size_t i = 0; i < sizeof(zero_bytes); ++i) { zero_bytes[i] = (unsigned char)(1 + (i % 251)); }
    for (size_t i = 0; i < sizeof(zero_bytes); ++i) {
        if (zero_bytes[i] != (unsigned char)(1 + (i % 251))) { return false; }
    }
    return initialized_word == 0x67546321;
}

static bool kernel_copy_state(void)
{
    static const char expected[] = "/boot/ELFCHK.ELF";
    /* Both bytes around this page boundary lie inside the BSS array. */
    uintptr_t boundary = ((uintptr_t)zero_bytes + APP_PAGE_BYTES) & ~(uintptr_t)(APP_PAGE_BYTES - 1);
    char *out = (char *)(boundary - 1);
    if (uos_arg(0, out, sizeof(expected)) != (int64_t)sizeof(expected) - 1) { return false; }
    for (size_t i = 0; i < sizeof(expected); ++i) {
        if (((volatile char *)out)[i] != expected[i]) { return false; }
    }
    return initialized_word == 0xd65f03c0u;
}

static struct app_args self_args(char mode)
{
    struct app_args args = {
        .count = 2,
        .used = sizeof("/boot/ELFCHK.ELF\0f"),
        .offset = {0, sizeof("/boot/ELFCHK.ELF")},
        .bytes = "/boot/ELFCHK.ELF\0f"};
    args.bytes[args.offset[1]] = mode;
    return args;
}

static bool fault_check(char mode, unsigned exception, uintptr_t address)
{
    struct app_args args = self_args(mode);
    int64_t child = uos_spawn(&args, 3);
    if (child <= 0) { return false; }
    uint64_t pid = (uint64_t)child;
    struct uos_child_info status;
    do {
        if (uos_child_poll(pid, &status)) { return false; }
        if (!status.finished) { (void)uos_sleep_ms(10); }
    } while (!status.finished);

    struct uos_fault_info fault;
    bool captured = uos_child_fault(pid, &fault) == 0;
    int64_t code = uos_wait(pid);
    return captured && code == 125 && fault.reason == UOS_STOP_FAULT && (fault.flags & UOS_FAULT_FAR_VALID) &&
        fault.far == address && (fault.esr >> 26) == exception && (fault.esr & 63) == 15 &&
        (exception != 0x24 || (fault.esr & (1u << 6)));
}

static int child_mode(char mode)
{
    if (mode == 'f') { return 0; }
    if (mode == 'm') { return change_state() ? 0 : 2; }
    if (mode == 'c') { return kernel_copy_state() ? 0 : 2; }
    if (mode == 't') {
        for (;;) {
            if (uos_sleep_ms(1000) || !initial_state()) { return 2; }
        }
    }
    if (mode == 'h') {
        if (!change_state()) { return 2; }
        while (!uos_sleep_ms(1000)) {
            if (initialized_word != 0x67546321 || zero_bytes[4096] != (1 + 4096 % 251)) { return 2; }
        }
        return 2;
    }
    if (mode == 'e') {
        struct app_args args = self_args('f');
        if (change_state()) { (void)uos_exec(&args); }
        return 2;
    }
    if (mode == 'r') {
        __asm__ volatile("strb wzr, [%0]" ::"r"(&readonly_byte) : "memory");
    } else if (mode == 'w') {
        __asm__ volatile("strb wzr, [%0]" ::"r"(&child_mode) : "memory");
    } else if (mode == 'x') {
        __asm__ volatile("blr %0" ::"r"(&initialized_word) : "x30", "memory");
    }
    return 2;
}

int app_main(void)
{
    if (!initial_state()) {
        uos_puts("FAIL: ELF data initialization or BSS zeroing.\n");
        return 1;
    }
    if (uos_argc() == 2) {
        char mode[2];
        return uos_arg(1, mode, sizeof(mode)) == 1 ? child_mode(mode[0]) : 2;
    }
    if (uos_argc() != 1) { return 2; }
    for (const char *mode = "mc"; *mode; ++mode) {
        struct app_args test = self_args(*mode);
        int64_t child = uos_spawn(&test, 3);
        if (child <= 0 || uos_wait((uint64_t)child) != 0 || !initial_state()) {
            uos_puts("FAIL: ELF child write leaked into the parent image.\n");
            return 1;
        }
    }
    if (!change_state()) {
        uos_puts("FAIL: ELF writable globals.\n");
        return 1;
    }
    struct app_args args = self_args('e');
    int64_t child = uos_spawn(&args, 3);
    if (child <= 0 || uos_wait((uint64_t)child) != 0 || initialized_word != 0x67546321 ||
        zero_bytes[4096] != (1 + 4096 % 251)) {
        uos_puts("FAIL: ELF globals across spawn and exec.\n");
        return 1;
    }
    if (!fault_check('r', 0x24, (uintptr_t)&readonly_byte) || !fault_check('w', 0x24, (uintptr_t)&child_mode) ||
        !fault_check('x', 0x20, (uintptr_t)&initialized_word)) {
        uos_puts("FAIL: ELF read-only or non-executable mappings.\n");
        return 1;
    }
    uos_puts("PASS: segmented ELF data, multi-page BSS, spawn/exec isolation, RO and NX faults.\n");
    uos_puts("PASS: private ELF changes after EL0 stores and cross-page syscall writes.\n");
    uos_puts("PASS: ELF initialized data loads beyond 32 KiB.\n");
    return 0;
}
