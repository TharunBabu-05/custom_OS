#ifndef OUROS_OURHV_CONTEXT_H
#define OUROS_OURHV_CONTEXT_H
#define HV_PC         248
#define HV_PSTATE     256
#define HV_SP0        264
#define HV_SP1        272
#define HV_SCTLR      280
#define HV_TTBR0      288
#define HV_TTBR1      296
#define HV_TCR        304
#define HV_MAIR       312
#define HV_AMAIR      320
#define HV_VBAR       328
#define HV_ELR1       336
#define HV_SPSR1      344
#define HV_ESR1       352
#define HV_FAR1       360
#define HV_CPACR      368
#define HV_CONTEXTID  376
#define HV_TPIDR0     384
#define HV_TPIDRRO    392
#define HV_TPIDR1     400
#define HV_CNTKCTL    408
#define HV_CNTV_CVAL  416
#define HV_CNTV_CTL   424
#define HV_CNT_OFFSET 432
#define HV_ESR        440
#define HV_FAR        448
#define HV_HPFAR      456
#define HV_EXIT_KIND         464
#define HV_CONTEXT_SIZE      472
#define HV_HOST_CPUS         4
#define HV_CPU_V2_CONTEXT    0
#define HV_CPU_HOST_CONTEXT  8
#define HV_CPU_HOST_CONTROLS 480
#define HV_CPU_HOST_FP       576
#define HV_CPU_SIZE          1104
#ifndef __ASSEMBLER__
#include <stdint.h>
#include <stddef.h>
struct hv_context {
    uint64_t x[31],pc,pstate,sp0,sp1,sctlr,ttbr0,ttbr1,tcr,mair,amair,vbar,elr1,spsr1,esr1,far1,
        cpacr,contextid,tpidr0,tpidrro,tpidr1,cntkctl,cntv_cval,cntv_ctl,cnt_offset,esr,far,hpfar,exit_kind;
};
_Static_assert(sizeof(struct hv_context)==HV_CONTEXT_SIZE && offsetof(struct hv_context,cnt_offset)==HV_CNT_OFFSET &&
               offsetof(struct hv_context,exit_kind)==HV_EXIT_KIND,"OurHV EL2 context layout");
_Static_assert(HV_CPU_HOST_CONTEXT+HV_CONTEXT_SIZE<=HV_CPU_HOST_CONTROLS &&
               HV_CPU_HOST_CONTROLS+88<=HV_CPU_HOST_FP && (HV_CPU_HOST_FP%16)==0 &&
               (HV_CPU_SIZE%16)==0,"OurHV per-CPU EL2 state layout");
#endif
#endif
