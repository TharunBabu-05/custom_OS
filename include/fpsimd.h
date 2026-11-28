#ifndef OS_FPSIMD_H
#define OS_FPSIMD_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
/* One EL0 FP/SIMD context: V0..V31, then FPSR and FPCR. */
struct fp_state { _Alignas(16) uint64_t v[64];uint32_t fpsr,fpcr;uint64_t reserved; };
_Static_assert(sizeof(struct fp_state)==528,"FP state layout");
_Static_assert(offsetof(struct fp_state,fpsr)==512,"FP status offset");
/* Assembly helpers. The kernel never uses FP/SIMD itself; these move the
 * EL0 register file and select whether EL0 accesses trap (EC 0x07). EL1
 * accesses never trap once fp_access has run on a CPU. */
void fp_save(struct fp_state *);
void fp_load(const struct fp_state *);
void fp_zero(void);
void fp_access(bool el0);
#endif
