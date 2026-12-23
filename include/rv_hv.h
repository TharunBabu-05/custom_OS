#ifndef OUR_RV64_HV_H
#define OUR_RV64_HV_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct uos_hv_call;

enum { RV_HV_VMS = 2, RV_HV_HARTS = 4, RV_HV_CONSOLE_CAP = 1024, RV_HV_EVENTS = 16, RV_HV_MAX_PAGES = 512 };

#define RV_CSR_SSTATUS 0x100
#define RV_CSR_SIE 0x104
#define RV_CSR_STVEC 0x105
#define RV_CSR_SCOUNTEREN 0x106
#define RV_CSR_SSCRATCH 0x140
#define RV_CSR_SEPC 0x141
#define RV_CSR_SCAUSE 0x142
#define RV_CSR_STVAL 0x143
#define RV_CSR_SIP 0x144
#define RV_CSR_SATP 0x180

#define RV_CSR_VSSTATUS 0x200
#define RV_CSR_VSIE 0x204
#define RV_CSR_VSTVEC 0x205
#define RV_CSR_VSSCRATCH 0x240
#define RV_CSR_VSEPC 0x241
#define RV_CSR_VSCAUSE 0x242
#define RV_CSR_VSTVAL 0x243
#define RV_CSR_VSIP 0x244
#define RV_CSR_VSATP 0x280

#define RV_CSR_HSTATUS 0x600
#define RV_CSR_HEDELEG 0x602
#define RV_CSR_HIDELEG 0x603
#define RV_CSR_HIE 0x604
#define RV_CSR_HTIMEDELTA 0x605
#define RV_CSR_HCOUNTEREN 0x606
#define RV_CSR_HTVAL 0x643
#define RV_CSR_HIP 0x644
#define RV_CSR_HVIP 0x645
#define RV_CSR_HTINST 0x64a
#define RV_CSR_HGATP 0x680

#define RV_SSTATUS_SIE (1ULL << 1)
#define RV_SSTATUS_SPIE (1ULL << 5)
#ifndef RV_SSTATUS_SPP
#define RV_SSTATUS_SPP 0x100
#endif
#define RV_SSTATUS_SUM (1ULL << 18)

#define RV_HSTATUS_SPV (1ULL << 7)
#define RV_HSTATUS_SPVP (1ULL << 8)
#define RV_HSTATUS_VTW (1ULL << 21)

#define RV_PTE_VALID (1ULL << 0)
#define RV_PTE_READ (1ULL << 1)
#define RV_PTE_WRITE (1ULL << 2)
#define RV_PTE_EXEC (1ULL << 3)
#define RV_PTE_USER (1ULL << 4)
#define RV_PTE_ACCESSED (1ULL << 6)
#define RV_PTE_DIRTY (1ULL << 7)

#define RV_HV_PTE_STAGE2 (RV_PTE_VALID | RV_PTE_USER | RV_PTE_ACCESSED)
#define RV_HEDELEG_GUEST ((1ULL << 8) | (1ULL << 12) | (1ULL << 13) | (1ULL << 15))
#define RV_HIDELEG_GUEST ((1ULL << 2) | (1ULL << 6) | (1ULL << 10))
#define RV_HVIP_VSSIP (1ULL << 2)
#define RV_HVIP_VSTIP (1ULL << 6)
#define RV_HVIP_VSEIP (1ULL << 10)

enum {
    RV_CAUSE_INST_MISALIGNED = 0,
    RV_CAUSE_ILLEGAL_INST = 2,
    RV_CAUSE_BREAKPOINT = 3,
    RV_CAUSE_ECALL_U = 8,
    RV_CAUSE_ECALL_VS = 10,
    RV_CAUSE_INST_PAGE_FAULT = 12,
    RV_CAUSE_LOAD_PAGE_FAULT = 13,
    RV_CAUSE_STORE_PAGE_FAULT = 15,
    RV_CAUSE_INST_GUEST_PF = 20,
    RV_CAUSE_LOAD_GUEST_PF = 21,
    RV_CAUSE_VIRTUAL_INST = 22,
    RV_CAUSE_STORE_GUEST_PF = 23
};

#define RV_CAUSE_IRQ (1ULL << 63)
enum { RV_IRQ_SOFT = 1, RV_IRQ_TIMER = 5, RV_IRQ_EXTERNAL = 9 };

#define RV_SBI_EID_BASE 0x10UL
#define RV_SBI_EID_TIME 0x54494d45UL
#define RV_SBI_EID_IPI 0x735049UL
#define RV_SBI_EID_HSM 0x48534dUL
#define RV_SBI_EID_SRST 0x53525354UL
#define RV_SBI_EID_DBCN 0x4442434eUL
#define RV_SBI_EID_PUTCHAR 0x01UL
#define RV_SBI_EID_GETCHAR 0x02UL

#define RV_SBI_OK 0L
#define RV_SBI_ERR_FAILED (-1L)
#define RV_SBI_ERR_NOT_SUPPORTED (-2L)
#define RV_SBI_ERR_INVALID_PARAM (-3L)
#define RV_SBI_ERR_DENIED (-4L)
#define RV_SBI_ERR_INVALID_ADDRESS (-5L)
#define RV_SBI_ERR_ALREADY_AVAILABLE (-6L)
#define RV_SBI_ERR_ALREADY_STARTED (-7L)
#define RV_SBI_ERR_ALREADY_STOPPED (-8L)

struct rv_hv_vcpu {
    uint64_t x[32];
    uint64_t sepc;
    uint64_t sstatus;
    uint64_t hstatus;
    uint64_t scause;
    uint64_t stval;
    uint64_t htval;
    uint64_t htinst;
    uint64_t vsstatus;
    uint64_t vsie;
    uint64_t vstvec;
    uint64_t vsscratch;
    uint64_t vsepc;
    uint64_t vscause;
    uint64_t vstval;
    uint64_t vsatp;
    uint64_t hvip;
    uint64_t hedeleg;
    uint64_t hideleg;
    uint64_t hgatp;
    uint64_t htimedelta;
    uint64_t timer_deadline;
    uint64_t sie;
    uint64_t pending_vip;
    uint32_t id;
    uint8_t online;
    uint8_t halted;
    uint8_t exit_kind;
    uint8_t reserved;
};

int rv_hv_probe(void);
bool rv_hv_available(void);
void rv_hv_vcpu_enter(struct rv_hv_vcpu *vcpu);
bool rv_hv_check(void);
bool rv_hv_smp_check(void);
int64_t rv_hv_ioctl(uintptr_t owner, unsigned request, void *data, size_t bytes);
void rv_hv_owner_close(uintptr_t owner);
unsigned rv_hv_active_vms(void);
#endif
