#ifndef HOST_BLOCK_FAULT_MODEL_H
#define HOST_BLOCK_FAULT_MODEL_H

#include "block.h"
#include <assert.h>
#include <string.h>

/* Pending sectors may persist in any order until a successful barrier.
 * Reopening after a cut discards the uncommitted overlay. */
enum { FAULT_SECTORS = 160, FAULT_TRIALS = 5000, FAULT_SECTOR_BYTES = 512 };
enum fault_commit { FAULT_DROP_PENDING, FAULT_PERSIST_SUBSET, FAULT_TEAR_SECTOR, FAULT_MODES };
struct fault_sector {
    uint64_t lba;
    bool valid, dirty;
    unsigned char stable[FAULT_SECTOR_BYTES], pending[FAULT_SECTOR_BYTES];
};
struct fault_media {
    struct block_device backing;
    struct fault_sector sector[FAULT_SECTORS];
    uint32_t random;
    unsigned events, cut, mode, used;
    bool stopped;
};

static uint32_t fault_next(struct fault_media *m)
{
    m->random ^= m->random << 13;
    m->random ^= m->random >> 17;
    m->random ^= m->random << 5;
    return m->random;
}

static struct fault_sector *fault_find(struct fault_media *m, uint64_t lba)
{
    for (unsigned i = 0; i < m->used; ++i) {
        if (m->sector[i].lba == lba) { return &m->sector[i]; }
    }
    return NULL;
}

static enum block_result fault_read(void *context, uint64_t lba, unsigned char *bytes)
{
    struct fault_media *m = context;
    struct fault_sector *sector = fault_find(m, lba);
    if (sector && (sector->dirty || sector->valid)) {
        memcpy(bytes, sector->dirty ? sector->pending : sector->stable, FAULT_SECTOR_BYTES);
        return BLOCK_OK;
    }
    return m->backing.read(m->backing.context, lba, bytes);
}

static enum block_result fault_barrier(struct fault_media *m, bool cut)
{
    unsigned order[FAULT_SECTORS], count = 0;
    for (unsigned i = 0; i < m->used; ++i) {
        if (m->sector[i].dirty) { order[count++] = i; }
    }
    unsigned survive = cut ? (m->mode ? fault_next(m) % (count + 1) : 0) : count;
    for (unsigned i = 0; i < survive; ++i) {
        unsigned other = i + fault_next(m) % (count - i);
        unsigned index = order[other];
        order[other] = order[i];
        order[i] = index;
        struct fault_sector *sector = &m->sector[index];
        if (cut && m->mode == FAULT_TEAR_SECTOR && i + 1 == survive) {
            if (!sector->valid && m->backing.read(m->backing.context, sector->lba, sector->stable) != BLOCK_OK) {
                return BLOCK_IO;
            }
            unsigned torn = 1 + fault_next(m) % (FAULT_SECTOR_BYTES - 1);
            memcpy(sector->stable, sector->pending, torn);
        } else {
            memcpy(sector->stable, sector->pending, FAULT_SECTOR_BYTES);
        }
        sector->valid = true;
        sector->dirty = false;
    }
    if (cut) {
        for (unsigned i = 0; i < m->used; ++i) { m->sector[i].dirty = false; }
        m->stopped = true;
        return BLOCK_IO;
    }
    return BLOCK_OK;
}

static enum block_result fault_write(void *context, uint64_t lba, const unsigned char *bytes)
{
    struct fault_media *m = context;
    if (m->stopped) { return BLOCK_IO; }
    struct fault_sector *sector = fault_find(m, lba);
    if (!sector) {
        assert(m->used < FAULT_SECTORS);
        sector = &m->sector[m->used++];
        sector->lba = lba;
        sector->valid = false;
    }
    sector->dirty = true;
    memcpy(sector->pending, bytes, FAULT_SECTOR_BYTES);
    return ++m->events == m->cut ? fault_barrier(m, true) : BLOCK_OK;
}

static enum block_result fault_flush(void *context)
{
    struct fault_media *m = context;
    if (m->stopped) { return BLOCK_IO; }
    return fault_barrier(m, ++m->events == m->cut);
}

static struct block_device fault_device(struct fault_media *m, struct block_device backing)
{
    m->backing = backing;
    backing.context = m;
    backing.read = fault_read;
    backing.write = fault_write;
    backing.flush = fault_flush;
    backing.read_batch = NULL;
    backing.write_batch = NULL;
    return backing;
}

static void fault_trial(struct fault_media *m, unsigned trial)
{
    m->used = 0;
    m->stopped = false;
    m->events = 0;
    m->mode = trial % FAULT_MODES;
    m->cut = 0;
}
#endif
