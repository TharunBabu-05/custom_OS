#include "block_queue.h"
#include <string.h>

/* One bounce buffer for merged reads; the queue runs on one CPU. */
static unsigned char merge_buffer[BLOCK_QUEUE_MERGE_MAX * 512];

void block_queue_init(
    struct block_queue *q, const struct block_device *device, uint64_t read_deadline, uint64_t write_deadline)
{ *q = (struct block_queue){.device = device, .read_deadline = read_deadline, .write_deadline = write_deadline}; }

bool block_queue_submit(struct block_queue *q, struct block_request *r, uint64_t now)
{
    if (!q || !q->device || !r || (unsigned)r->op > BLOCK_OP_FLUSH || (r->flags & ~BLOCK_REQ_FUA) ||
        (r->flags && r->op != BLOCK_OP_WRITE) || (r->flags && !q->device->flush) ||
        (r->op != BLOCK_OP_FLUSH &&
         (!r->count || !r->buffer || r->lba >= q->device->sectors || r->count > q->device->sectors - r->lba)) ||
        (r->op == BLOCK_OP_READ && !q->device->read) || (r->op == BLOCK_OP_WRITE && !q->device->write) ||
        (r->op == BLOCK_OP_FLUSH && !q->device->flush)) {
        return false;
    }
    for (struct block_request *pending = q->pending; pending; pending = pending->next) {
        if (pending == r) { return false; }
    }
    r->next = NULL;
    r->sequence = ++q->sequence;
    if (!r->deadline) {
        uint64_t delay = r->op == BLOCK_OP_READ ? q->read_deadline : q->write_deadline;
        r->deadline = delay > UINT64_MAX - now ? UINT64_MAX : now + delay;
    }
    struct block_request **link = &q->pending;
    while (*link) { link = &(*link)->next; }
    *link = r;
    if (r->op == BLOCK_OP_WRITE) { ++q->pending_writes; }
    ++q->stats.submitted;
    return true;
}

bool block_queue_idle(const struct block_queue *q) { return !q->pending; }

static void finish(struct block_queue *q, struct block_request *r, enum block_result result)
{
    struct block_request **link = &q->pending;
    while (*link != r) { link = &(*link)->next; }
    *link = r->next;
    r->next = NULL;
    if (r->op == BLOCK_OP_WRITE) { --q->pending_writes; }
    ++q->stats.completed;
    if (result != BLOCK_OK) { ++q->stats.failures; }
    if (r->complete) { r->complete(r, result); }
}

/* Preserve dependencies before applying the elevator or read merging. */
static bool eligible(const struct block_queue *q, const struct block_request *r)
{
    if (!q->pending_writes) { return true; }
    for (const struct block_request *p = q->pending; p && p != r; p = p->next) {
        if (p->op == BLOCK_OP_FLUSH ||
            ((p->op == BLOCK_OP_WRITE || r->op == BLOCK_OP_WRITE) && p->lba < r->lba + r->count &&
             r->lba < p->lba + p->count)) {
            return false;
        }
    }
    return true;
}

/* The request to serve next among those before the first barrier. */
static struct block_request *choose(struct block_queue *q, uint64_t now)
{
    struct block_request *late = NULL, *ahead = NULL, *lowest = NULL;
    for (struct block_request *r = q->pending; r && r->op != BLOCK_OP_FLUSH; r = r->next) {
        if (!eligible(q, r)) { continue; }
        if (r->deadline <= now && (!late || r->deadline < late->deadline)) { late = r; }
        if (r->lba >= q->head && (!ahead || r->lba < ahead->lba)) { ahead = r; }
        if (!lowest || r->lba < lowest->lba) { lowest = r; }
    }
    if (late) { ++q->stats.deadline_dispatches; }
    return late ? late : ahead ? ahead : lowest;
}

static enum block_result flush_request(struct block_queue *q)
{
    ++q->stats.flushes;
    return q->raw ? q->device->flush(q->device->context) : block_flush(q->device);
}

static enum block_result transfer_raw(struct block_queue *q, const struct block_request *r)
{
    const struct block_device *d = q->device;
    unsigned done = 0;
    while (done < r->count) {
        unsigned count = r->count - done, limit = block_batch_limit(d);
        if (count > limit) { count = limit; }
        unsigned char *buffer = r->buffer + (size_t)done * 512;
        enum block_result result;
        if (r->op == BLOCK_OP_READ && count > 1 && d->read_batch) {
            result = d->read_batch(d->context, r->lba + done, buffer, count);
        } else if (r->op == BLOCK_OP_WRITE && count > 1 && d->write_batch) {
            result = d->write_batch(d->context, r->lba + done, buffer, count);
        } else {
            count = 1;
            result = r->op == BLOCK_OP_READ ? d->read(d->context, r->lba + done, buffer)
                                            : d->write(d->context, r->lba + done, buffer);
        }
        if (result != BLOCK_OK) { return result; }
        done += count;
    }
    return BLOCK_OK;
}

static enum block_result write_request(struct block_queue *q, const struct block_request *r)
{
    enum block_result result = BLOCK_OK;
    if (q->raw) {
        result = transfer_raw(q, r);
    } else {
        for (unsigned i = 0; result == BLOCK_OK && i < r->count; ++i) {
            result = block_write(q->device, r->lba + i, r->buffer + (size_t)i * 512);
        }
    }
    if (result == BLOCK_OK && (r->flags & BLOCK_REQ_FUA)) {
        result = flush_request(q);
        if (result == BLOCK_OK) { ++q->stats.fua_writes; }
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
                if (c->op == BLOCK_OP_READ && c->lba == next && eligible(q, c)) {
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
    if (q->raw) {
        result = transfer_raw(q, first);
    } else {
        for (unsigned i = 0; result == BLOCK_OK && i < first->count; ++i) {
            result = block_read(q->device, first->lba + i, first->buffer + (size_t)i * 512);
        }
    }
    q->head = first->lba + first->count;
    finish(q, first, result);
}

unsigned block_queue_run(struct block_queue *q, uint64_t now, unsigned budget)
{
    if (q->running) { return 0; }
    q->running = true;
    unsigned ran = 0;
    while (q->pending && ran < budget) {
        ++ran;
        ++q->stats.dispatches;
        if (q->pending->op == BLOCK_OP_FLUSH) {
            finish(q, q->pending, flush_request(q));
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
    q->running = false;
    return ran;
}

static void sync_complete(struct block_request *r, enum block_result result)
{ *(enum block_result *)r->context = result; }

static enum block_result
queue_io(void *context, enum block_op op, uint64_t lba, void *buffer, unsigned count, unsigned flags)
{
    struct block_queue *q = context;
    if (q->running || !block_queue_idle(q)) { return BLOCK_NOT_READY; }
    enum block_result result = BLOCK_IO;
    struct block_request request = {
        .op = op,
        .lba = lba,
        .buffer = buffer,
        .count = count,
        .flags = flags,
        .complete = sync_complete,
        .context = &result};
    if (!block_queue_submit(q, &request, 0)) { return BLOCK_ARGUMENT; }
    (void)block_queue_run(q, 0, 1);
    return result;
}

void block_queue_attach(struct block_queue *q, struct block_device *device)
{
    block_queue_init(q, device, 0, 0);
    q->transport = *device;
    q->transport.queue_io = NULL;
    q->transport.queue_context = NULL;
    q->device = &q->transport;
    q->raw = true;
    device->queue_context = q;
    device->queue_io = queue_io;
}
