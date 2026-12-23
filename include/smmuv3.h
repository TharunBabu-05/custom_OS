#ifndef OUROS_SMMUV3_H
#define OUROS_SMMUV3_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
struct smmu_domain {
    uint64_t memory;
    unsigned sid;
};
struct smmu_region {
    uint64_t physical;
    size_t bytes;
};
bool smmu_command(const char *, uintptr_t);
bool smmu_enabled(void);
bool smmu_bind(struct smmu_domain *, unsigned sid, uint64_t physical, size_t bytes);
bool smmu_bind_regions(struct smmu_domain *, unsigned sid, const struct smmu_region *, size_t);
bool smmu_unbind(struct smmu_domain *);
bool smmu_write_fault(unsigned sid, uint64_t address);
#endif
