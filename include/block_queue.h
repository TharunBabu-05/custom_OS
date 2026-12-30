#ifndef OS_BLOCK_QUEUE_H
#define OS_BLOCK_QUEUE_H
#include "block.h"
#include <stdbool.h>
#include <stdint.h>

/* Asynchronous block request queue (kernel plan task 554).
 *
 * block_queue_submit() only queues a request and returns. block_queue_run()
 * dispatches queued requests to the device and calls each request's
 * completion with its result. Ordering inside the queue:
 *   - A FLUSH is a barrier: requests submitted before it complete before it,
 *     and requests after it wait until it completes.
 *   - Within a barrier segment the request whose deadline has passed goes
 *     first (earliest deadline); otherwise an elevator serves the lowest LBA
 *     at or after the head, wrapping to the lowest LBA.
 *   - Contiguous reads merge into one batched device read when the device
 *     offers read_batch.
 *   - A write with BLOCK_REQ_FUA is followed by a device flush before it
 *     completes.
 * The caller owns each request and its buffer until its completion runs. */
enum { BLOCK_QUEUE_MERGE_MAX = 64 };
struct block_request {
    struct block_request *next;
    enum block_op op;
    unsigned flags, count; /* count: 512-byte sectors */
    uint64_t lba, deadline, sequence;
    unsigned char *buffer;
    void (*complete)(struct block_request *, enum block_result);
    void *context;
};
struct block_queue_stats {
    uint64_t submitted, completed, dispatches, merged, deadline_dispatches, flushes, failures, fua_writes;
};
struct block_queue {
    const struct block_device *device;
    struct block_request *pending; /* submission order */
    uint64_t head, sequence, read_deadline, write_deadline;
    struct block_queue_stats stats;
    struct block_device transport;
    unsigned pending_writes;
    bool raw, running;
};

/* Deadlines are in the caller's clock units (now passed to submit and run). */
void block_queue_init(
    struct block_queue *, const struct block_device *, uint64_t read_deadline, uint64_t write_deadline);
bool block_queue_submit(struct block_queue *, struct block_request *, uint64_t now);
/* Dispatch at most budget device operations; returns how many ran. */
unsigned block_queue_run(struct block_queue *, uint64_t now, unsigned budget);
bool block_queue_idle(const struct block_queue *);
/* Attach a boot-CPU-owned transport. Copies of device share the same queue;
 * the transport and the queue must live until all mounts are detached. */
void block_queue_attach(struct block_queue *, struct block_device *);
#endif
