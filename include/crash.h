#ifndef OS_CRASH_H
#define OS_CRASH_H
#include "exception.h"
typedef bool (*crash_read)(void *, uint64_t, void *, size_t);
void crash_enable(bool);
bool crash_enabled(void);
void crash_kernel(const struct exception_frame *);
void crash_user(
    const struct exception_frame *, uint64_t sp, uint64_t low, uint64_t top, const char *path, uint64_t bias,
    uint64_t pid, crash_read, void *);
void crash_service(void);
/* The kernel function containing address, or NULL; *delta is the offset. */
const char *crash_kernel_symbol(uint64_t address, uint64_t *delta);
bool crash_command(const char *);
/* A seeded EL1 panic of one kind (task 616); returns only on a bad kind. */
bool crash_panic_test(const char *kind);
#endif
