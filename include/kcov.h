#ifndef OUROS_KCOV_H
#define OUROS_KCOV_H
/* Kernel coverage (task 618). A -KernelCoverage build compiles the kernel
 * with -fsanitize-coverage=trace-pc: every basic block calls
 * __sanitizer_cov_trace_pc, which sets the bit for its call site in
 * kcov_map (one bit per 4-byte text slot from __text_start). QEMU tests save
 * the map through QMP (scripts/kcov/sitecustomize.py) and
 * scripts/kernel-coverage.py maps it to sources. Other builds keep only the
 * `kcov` monitor command, which says coverage is not built in. */
#include <stdbool.h>
#include <stdint.h>
enum { KCOV_TEXT_MAX = 4u << 20 };
extern uint8_t kcov_map[];
void kcov_enable(void);
bool kcov_command(const char *line);
/* Blocks reached since boot, counted as their bits are first set (0 when
 * coverage is not built in), and /proc/kcov: "blocks N" and "enabled 0|1". */
uint64_t kcov_blocks(void);
struct proc_output;
void kcov_proc(struct proc_output *out);
#endif
