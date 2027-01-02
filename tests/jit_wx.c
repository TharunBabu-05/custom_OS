#include <string.h>
#include "user.h"

int app_main(void)
{
    /* Both runtimes reject executable mmap before the JIT sealing step. */
    int64_t rwx = uos_mmap(NULL, 4096, UOS_READ | UOS_WRITE | UOS_PROT_EXEC, UOS_MAP_PRIVATE | UOS_MAP_ANON, 0, 0);
    if (rwx != UOS_ERROR && rwx != UOS_EACCES) { return 1; }
    int64_t plain = uos_mmap(NULL, 4096, UOS_READ | UOS_PROT_EXEC, UOS_MAP_PRIVATE | UOS_MAP_ANON, 0, 0);
    if (plain != UOS_ERROR && plain != UOS_EACCES) { return 2; }
    int64_t addr = uos_mmap(NULL, 4096, UOS_READ | UOS_WRITE, UOS_MAP_PRIVATE | UOS_MAP_ANON | UOS_MAP_JIT, 0, 0);
    if (addr <= 0) { return 3; }
    uint8_t *code = (uint8_t *)(uintptr_t)addr;
#if defined(__aarch64__)
    uint32_t *w = (uint32_t *)(void *)code;
    w[0] = 0x52800540u; /* mov w0, #42 */
    w[1] = 0xd65f03c0u; /* ret */
#elif defined(__x86_64__)
    static const uint8_t x86_ret42[] = {0xb8, 42, 0, 0, 0, 0xc3};
    memcpy(code, x86_ret42, sizeof(x86_ret42));
#elif defined(__riscv) && __riscv_xlen == 64
    uint32_t *w = (uint32_t *)(void *)code;
    w[0] = 0x02a00513u; /* addi a0, zero, 42 */
    w[1] = 0x00008067u; /* ret */
#else
    (void)code;
#endif
    if (uos_mprotect(code, 4096, UOS_READ | UOS_PROT_EXEC) != 0) {
        (void)uos_munmap(code, 4096);
        return 4;
    }
    uint32_t (*fn)(void) = (uint32_t (*)(void))(uintptr_t)code;
    if (fn() != 42u) {
        (void)uos_munmap(code, 4096);
        return 5;
    }
    if (uos_mprotect(code, 4096, UOS_READ | UOS_WRITE) != UOS_EACCES) {
        (void)uos_munmap(code, 4096);
        return 6;
    }
    if (uos_munmap(code, 4096) != 0) { return 7; }
    uos_puts("PASS: one-way JIT W^X mapping executed and sealed.\n");
    return 0;
}
