/* Spectre-class mitigations on AArch64.
 *
 * v1 (bounds check bypass): user-supplied indexes are clamped with
 *    nospec_index() (include/nospec.h) after their bounds checks.
 * v2 (branch target injection): cores reporting ID_AA64PFR0_EL1.CSV2>=1
 *    keep branch predictions from crossing contexts. This is what
 *    the Cortex-A76 relies on; the report prints the value.
 * BHB (branch history injection): affected cores clear the branch history
 *    on every exception from EL0 with Arm's loop sequence; the loop count
 *    per core follows Arm's published list as used by Linux.
 * v4 (speculative store bypass): SCTLR_EL1.DSSBS=0 makes every exception
 *    enter EL1 with PSTATE.SSBS=0, and user state starts with SSBS=0.
 * v3 (Meltdown): the kernel stays mapped in user tables. That is safe on
 *    cores that report CSV3=1 or are not affected (A53, A76 and later);
 *    the report warns on a core known to be affected. */
#include "speculation.h"
#include "console.h"
#include <stdbool.h>

uint32_t exception_bhb_loops;
static uint64_t midr, pfr0, pfr1, mmfr1;

static unsigned part(void) { return (unsigned)(midr >> 4) & 0xfff; }
static bool arm_core(void) { return ((midr >> 24) & 0xff) == 0x41; }

static unsigned bhb_loop_count(void)
{
    if ((mmfr1 >> 60) & 0xf) { return 0; } /* ECBHB: hardware clears it. */
    if (!arm_core()) { return 0; }
    switch (part()) {
        case 0xd41:
        case 0xd42:
        case 0xd4b:
        case 0xd44: /* A78, A78AE, A78C, X1 */
        case 0xd47:
        case 0xd48:
        case 0xd49:
        case 0xd40: /* A710, X2, N2, V1 */ return 32;
        case 0xd0b:
        case 0xd0e:
        case 0xd0d:
        case 0xd0c: /* A76, A76AE, A77, N1 */ return 24;
        case 0xd07:
        case 0xd08: /* A57, A72 */ return 11;
        case 0xd09:
        case 0xd0a: /* A73, A75 */ return 8;
        default: return 0; /* A53, A55 and others: not affected. */
    }
}

/* Cortex-A75 is affected by Meltdown (v3); A57/A72 by v3a only. */
static bool meltdown_affected(void) { return arm_core() && part() == 0xd0a && !((pfr0 >> 60) & 0xf); }

void speculation_init(void)
{
    __asm__ volatile("mrs %0, midr_el1" : "=r"(midr));
    __asm__ volatile("mrs %0, id_aa64pfr0_el1" : "=r"(pfr0));
    __asm__ volatile("mrs %0, id_aa64pfr1_el1" : "=r"(pfr1));
    __asm__ volatile("mrs %0, id_aa64mmfr1_el1" : "=r"(mmfr1));
    /* DSSBS=0: PSTATE.SSBS is cleared on every exception into EL1. The
     * entry paths already write it as 0; clear it here for entries that
     * keep the loader's SCTLR_EL1. */
    uint64_t sctlr;
    __asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
    if (sctlr & (1ULL << 44)) {
        sctlr &= ~(1ULL << 44);
        __asm__ volatile("msr sctlr_el1, %0; isb" ::"r"(sctlr) : "memory");
    }
    /* MSR SSBS, #0 for the code running now (FEAT_SSBS only). */
    if ((pfr1 >> 4) & 0xf) { __asm__ volatile(".inst 0xd503403f" ::: "memory"); }
    __atomic_store_n(&exception_bhb_loops, bhb_loop_count(), __ATOMIC_RELEASE);
}

void speculation_report(void)
{
    uint64_t sctlr;
    __asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
    console_write("Speculation: midr=");
    console_hex(midr);
    console_write(" csv2=");
    console_u64((pfr0 >> 56) & 0xf);
    console_write(" csv3=");
    console_u64((pfr0 >> 60) & 0xf);
    console_write(" ssbs=");
    console_u64((pfr1 >> 4) & 0xf);
    console_write(" dssbs=");
    console_u64((sctlr >> 44) & 1);
    console_write(" ecbhb=");
    console_u64((mmfr1 >> 60) & 0xf);
    console_write(" bhb_loop=");
    console_u64(__atomic_load_n(&exception_bhb_loops, __ATOMIC_ACQUIRE));
    console_write(" v1=index-masking");
    console_write(meltdown_affected() ? " v3=AFFECTED-kernel-mapped\n" : " v3=not-affected\n");
}
