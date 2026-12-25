#include "block_queue.h"
#include <string.h>

/* One bounce buffer for merged reads; the queue runs on one CPU. */
static unsigned char merge_buffer[BLOCK_QUEUE_MERGE_MAX * 512];

void block_queue_init(
    struct block_queue *q, const struct block_device *device, uint64_t read_deadline, uint64_t write_deadline)
{ *q = (struct block_queue){.device = device, .read_deadline = read_deadline, .write_deadline = write_deadline}; }

bool block_queue_submit(struct block_queue *q, struct block_request *r, uint64_t now)
{
    if (!q || !q->device || !r || r->op > BLOCK_OP_FLUSH ||
        (r->op != BLOCK_OP_FLUSH &&
         (!r->count || !r->buffer || r->lba >= q->device->sectors || r->count > q->device->sectors - r->lba)) ||
        (r->op == BLOCK_OP_WRITE && !q->device->write) || (r->op == BLOCK_OP_FLUSH && !q->device->flush)) {
        return false;
    }
    r->next = NULL;
    r->sequence = ++q->sequence;
    if (!r->deadline) { r->deadline = now + (r->op == BLOCK_OP_READ ? q->read_deadline : q->write_deadline); }
    struct block_request **link = &q->pending;
    while (*link) { link = &(*link)->next; }
    *link = r;
    ++q->stats.submitted;
    return true;
}

bool block_queue_idle(const struct block_queue *q) { return !q->pending; }

static void finish(struct block_queue *q, struct block_request *r, enum block_result result)
{
    struct block_request **link = &q->pending;
    while (*link != r) { link = &(*link)->next; }
    *link = r->next;
    ++q->stats.completed;
    if (result != BLOCK_OK) { ++q->stats.failures; }
    if (r->complete) { r->complete(r, result); }
}

/* The request to serve next among those before the first barrier. */
static struct block_request *choose(struct block_queue *q, uint64_t now)
{
    struct block_request *late = NULL, *ahead = NULL, *lowest = NULL;
    for (struct block_request *r = q->pending; r && r->op != BLOCK_OP_FLUSH; r = r->next) {
        if (r->deadline <= now && (!late || r->deadline < late->deadline)) { late = r; }
        if (r->lba >= q->head && (!ahead || r->lba < ahead->lba)) { ahead = r; }
        if (!lowest || r->lba < lowest->lba) { lowest = r; }
    }
    if (late) { ++q->stats.deadline_dispatches; }
    return late ? late : ahead ? ahead : lowest;
}

static enum block_result write_request(struct block_queue *q, const struct block_request *r)
{
    enum block_result result = BLOCK_OK;
    for (unsigned i = 0; result == BLOCK_OK && i < r->count; ++i) {
        result = block_write(q->device, r->lba + i, r->buffer + (size_t)i * 512);
    }
    if (result == BLOCK_OK && (r->flags & BLOCK_REQ_FUA)) {
        result = block_flush(q->device);
        ++q->stats.flushes;
    }
    return result;
}

/* Serve first, merging queued reads that continue it contiguously. */
static void dispatch_read(struct block_queue *q, struct block_request *first)
{
    struct block_request *run[BLOCK_QUEUE_MERGE_MAX];
    unsigned members = 0, sectors = 0;
    unsigned limit = block_batch_limit(q->device);
    if (limit > BLOCK_QUEUE_MERGE_MAX) { limit = BLOCK_QUEUE_MERGE_MAX; }
    if (q->device->read_batch && limit > 1) {
        uint64_t next = first->lba;
        struct block_request *r = first;
        while (r && members < BLOCK_QUEUE_MERGE_MAX && sectors + r->count <= limit) {
            run[members++] = r;
            sectors += r->count;
            next = r->lba + r->count;
            r = NULL;
            for (struct block_request *c = q->pending; c && c->op != BLOCK_OP_FLUSH; c = c->next) {
                if (c->op == BLOCK_OP_READ && c->lba == next) {
                    r = c;
                    break;
                }
            }
        }
    }
    if (members > 1) {
        enum block_result result = q->device->read_batch(q->device->context, first->lba, merge_buffer, sectors);
        q->stats.merged += members - 1;
        size_t at = 0;
        for (unsigned i = 0; i < members; ++i) {
            if (result == BLOCK_OK) { memcpy(run[i]->buffer, merge_buffer + at, (size_t)run[i]->count * 512); }
            at += (size_t)run[i]->count * 512;
            q->head = run[i]->lba + run[i]->count;
            finish(q, run[i], result);
        }
        return;
    }
    enum block_result result = BLOCK_OK;
    for (unsigned i = 0; result == BLOCK_OK && i < first->count; ++i) {
        result = block_read(q->device, first->lba + i, first->buffer + (size_t)i * 512);
    }
    q->head = first->lba + first->count;
    finish(q, first, result);
}

unsigned block_queue_run(struct block_queue *q, uint64_t now, unsigned budget)
{
    unsigned ran = 0;
    while (q->pending && ran < budget) {
        ++ran;
        ++q->stats.dispatches;
        if (q->pending->op == BLOCK_OP_FLUSH) {
            ++q->stats.flushes;
            finish(q, q->pending, block_flush(q->device));
            continue;
        }
        struct block_request *r = choose(q, now);
        if (r->op == BLOCK_OP_READ) {
            dispatch_read(q, r);
        } else {
            enum block_result result = write_request(q, r);
            q->head = r->lba + r->count;
            finish(q, r, result);
        }
    }
    return ran;
}
