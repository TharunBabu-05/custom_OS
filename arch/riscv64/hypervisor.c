#include "virt.h"
#include <string.h>

enum { GUEST_CODE=0x1000,GUEST_DATA=0x2000,GUEST_HOLE=0x3000 };
enum { PTE_VALID=1,PTE_READ=2,PTE_WRITE=4,PTE_EXEC=8,PTE_USER=16,PTE_ACCESSED=64,PTE_DIRTY=128 };
enum { VS_ECALL=10,GUEST_LOAD_FAULT=21,GUEST_STORE_FAULT=23 };
struct guest_exit { uint64_t cause,address,value; };
extern void rv_hv_enter(unsigned operation,uintptr_t entry,struct guest_exit *);
extern const unsigned char rv_hv_guest[],rv_hv_guest_end[];

static _Alignas(4*RV_PAGE) uint64_t stage2[2048];
static _Alignas(RV_PAGE) uint64_t middle[512],leaves[512];
static _Alignas(RV_PAGE) unsigned char code[RV_PAGE];
static _Alignas(RV_PAGE) uint64_t data[RV_PAGE/sizeof(uint64_t)];

static uint64_t pte(const void *address,unsigned flags)
{ return ((uintptr_t)address>>12)<<10 | flags | PTE_VALID; }

bool rv_hv_check(void)
{
    size_t bytes=(uintptr_t)rv_hv_guest_end-(uintptr_t)rv_hv_guest;
    if (!bytes || bytes>sizeof(code)) { return false; }
    memcpy(code,rv_hv_guest,bytes);
    data[0]=17;
    stage2[0]=pte(middle,0);
    middle[0]=pte(leaves,0);
    leaves[GUEST_CODE/RV_PAGE]=pte(code,PTE_READ|PTE_EXEC|PTE_USER|PTE_ACCESSED);
    leaves[GUEST_DATA/RV_PAGE]=pte(data,PTE_READ|PTE_WRITE|PTE_USER|PTE_ACCESSED|PTE_DIRTY);
    uint64_t root=UINT64_C(8)<<60 | ((uintptr_t)stage2>>12);
    uint64_t old_g,old_vs,old_delegation,old_sie;
    __asm__ volatile("csrrw %0,sie,zero; csrrw %1,0x680,%4; csrrw %2,0x280,zero; csrrw %3,0x602,zero"
        : "=&r"(old_sie),"=&r"(old_g),"=&r"(old_vs),"=&r"(old_delegation) : "r"(root) : "memory");
    __asm__ volatile(".option push; .option arch,+h; hfence.gvma; hfence.vvma; fence.i; .option pop" ::: "memory");
    struct guest_exit run,read,store;
    rv_hv_enter(0,GUEST_CODE,&run);
    rv_hv_enter(1,GUEST_CODE,&read);
    rv_hv_enter(2,GUEST_CODE,&store);
    __asm__ volatile("csrw 0x680,%0; csrw 0x280,%1; csrw 0x602,%2;"
        ".option push; .option arch,+h; hfence.gvma; hfence.vvma; .option pop; csrw sie,%3"
        :: "r"(old_g),"r"(old_vs),"r"(old_delegation),"r"(old_sie) : "memory");
    return run.cause==VS_ECALL && run.value==42 && data[0]==42 &&
        read.cause==GUEST_LOAD_FAULT && read.address==GUEST_HOLE/4 &&
        store.cause==GUEST_STORE_FAULT && store.address==GUEST_CODE/4;
}
