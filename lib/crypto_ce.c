#include "crypto_ce.h"
#ifdef OUROS_KERNEL_CRYPTO
#include "user_abi.h"
unsigned crypto_ce_features(void)
{
    uint64_t isar, pfr;
    __asm__ volatile("mrs %0, id_aa64isar0_el1" : "=r"(isar));
    __asm__ volatile("mrs %0, id_aa64pfr0_el1" : "=r"(pfr));
    if (((pfr >> 16) & 15) == 15 || ((pfr >> 20) & 15) == 15) { return 0; }
    unsigned aes = (isar >> 4) & 15, sha = (isar >> 12) & 15;
    return UOS_SYSTEM_FPSIMD | (aes >= 1 && aes <= 2 ? UOS_SYSTEM_AES : 0) | (aes == 2 ? UOS_SYSTEM_PMULL : 0) |
        (sha >= 1 && sha <= 2 ? UOS_SYSTEM_SHA2 : 0);
}
#else
#include "user.h"
unsigned crypto_ce_features(void)
{
    int64_t value = uos_call2(UOS_SYS_CRYPTO_FEATURES, 0, 0);
    return value >= 0 ? (unsigned)value : 0;
}
#endif
