#ifndef OUROS_PARTITION_H
#define OUROS_PARTITION_H
#include "block.h"

/* GPT IDs are the 16 on-disk GUID bytes. MBR IDs use the disk signature
 * followed by the one-based primary partition number and eleven zero bytes. */
enum partition_scheme { PARTITION_MBR=1, PARTITION_GPT };
struct partition_id { enum partition_scheme scheme;unsigned char bytes[16]; };
struct disk_partition {
    struct partition_id id;
    uint64_t first,sectors;
    unsigned number;
    unsigned char type[16];
};
enum partition_result { PARTITION_OK,PARTITION_INVALID,PARTITION_IO,PARTITION_MISSING,PARTITION_AMBIGUOUS };
typedef void (*partition_visit)(const struct disk_partition *,void *);
enum partition_result partition_scan(const struct block_device *,partition_visit,void *);
enum partition_result partition_find(const struct block_device *const *,size_t,const struct partition_id *,
                                     size_t *device_index,struct disk_partition *);
bool partition_parse_id(const char *,struct partition_id *);
#endif
