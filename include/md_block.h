#ifndef OUROS_MD_BLOCK_H
#define OUROS_MD_BLOCK_H
#include "block.h"

enum md_layout { MD_MIRROR, MD_STRIPE };
struct md_block {
    struct block_device device, members[2];
    enum md_layout layout;
    unsigned online, stripe_sectors;
};

/* The caller supplies authoritative member zero for a newly assembled mirror.
 * Member one becomes readable only after a complete, flushed rebuild. */
bool md_block_init(struct md_block *,enum md_layout,const struct block_device *,
                   const struct block_device *,unsigned stripe_sectors);
enum block_result md_block_rebuild(struct md_block *,unsigned target);
#endif
