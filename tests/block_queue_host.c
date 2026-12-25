/* Block request queue (kernel plan task 554): elevator order and read
 * merging, deadlines, flush barriers, FUA, completions and data. */
#include "host_assert.h"
#include "block_queue.h"
#include <stdio.h>
#include <string.h>

enum { DISK = 4096 };
static unsigned char disk[DISK][512];
static char trace[512];
static unsigned completions, failures;

static void note(const char *text)
{
    size_t used = strlen(trace);
    snprintf(trace + used, sizeof(trace) - used, "%s%s", used ? " " : "", text);
}
static enum block_result fake_read(void *context, uint64_t lba, unsigned char *sector)
{
    (void)context;
    char text[24];
    snprintf(text, sizeof(text), "r%llu", (unsigned long long)lba);
    note(text);
    memcpy(sector, disk[lba], 512);
    return BLOCK_OK;
}
static enum block_result fake_batch(void *context, uint64_t lba, unsigned char *sectors, unsigned count)
{
    (void)context;
    char text[24];
    snprintf(text, sizeof(text), "b%llu+%u", (unsigned long long)lba, count);
    note(text);
    for (unsigned i = 0; i < count; ++i) { memcpy(sectors + (size_t)i * 512, disk[lba + i], 512); }
    return BLOCK_OK;
}
static enum block_result fake_write(void *context, uint64_t lba, const unsigned char *sector)
{
    (void)context;
    char text[24];
    snprintf(text, sizeof(text), "w%llu", (unsigned long long)lba);
    note(text);
    memcpy(disk[lba], sector, 512);
    return BLOCK_OK;
}
static enum block_result fake_flush(void *context)
{
    (void)context;
    note("f");
    return BLOCK_OK;
}
static const struct block_device device = {
    .name = "fake",
    .sectors = DISK,
    .capacity_known = true,
    .read = fake_read,
    .write = fake_write,
    .flush = fake_flush,
    .read_batch = fake_batch,
    .batch_sectors = 8};

static void done(struct block_request *r, enum block_result result)
{
    (void)r;
    ++completions;
    failures += result != BLOCK_OK;
}

static struct block_request request(enum block_op op, uint64_t lba, unsigned count, unsigned char *buffer)
{ return (struct block_request){.op = op, .lba = lba, .count = count, .buffer = buffer, .complete = done}; }

int main(void)
{
    for (unsigned i = 0; i < DISK; ++i) { memset(disk[i], (int)(i * 7 + 1), 512); }
    struct block_queue q;
    block_queue_init(&q, &device, 50, 500);
    unsigned char buffers[8][4 * 512];

    /* Elevator from head 0: 10..12 merge into one batch, then 50, then 100. */
    struct block_request a = request(BLOCK_OP_READ, 100, 1, buffers[0]), b = request(BLOCK_OP_READ, 10, 1, buffers[1]),
                         c = request(BLOCK_OP_READ, 50, 1, buffers[2]), d = request(BLOCK_OP_READ, 11, 1, buffers[3]),
                         e = request(BLOCK_OP_READ, 12, 1, buffers[4]);
    struct block_request *order[] = {&a, &b, &c, &d, &e};
    for (unsigned i = 0; i < 5; ++i) { assert(block_queue_submit(&q, order[i], 0)); }
    assert(block_queue_run(&q, 1, 16) == 3 && block_queue_idle(&q));
    assert(!strcmp(trace, "b10+3 r50 r100") && completions == 5 && q.stats.merged == 2);
    assert(buffers[3][0] == (unsigned char)(11 * 7 + 1) && buffers[0][511] == (unsigned char)(100 * 7 + 1));

    /* A request past its deadline goes before the elevator's next pick. */
    trace[0] = 0;
    struct block_request low = request(BLOCK_OP_READ, 5, 1, buffers[0]),
                         high = request(BLOCK_OP_READ, 200, 1, buffers[1]);
    assert(block_queue_submit(&q, &low, 0) && block_queue_submit(&q, &high, 40));
    assert(block_queue_run(&q, 60, 1) == 1 && !strcmp(trace, "r5") && q.stats.deadline_dispatches == 1);
    assert(block_queue_run(&q, 60, 4) == 1 && !strcmp(trace, "r5 r200"));

    /* Flush is a barrier; FUA writes flush before they complete. */
    trace[0] = 0;
    memset(buffers[5], 0xa5, 512);
    struct block_request w1 = request(BLOCK_OP_WRITE, 300, 1, buffers[5]),
                         barrier = request(BLOCK_OP_FLUSH, 0, 0, NULL), w0 = request(BLOCK_OP_WRITE, 20, 1, buffers[5]),
                         fua = request(BLOCK_OP_WRITE, 30, 1, buffers[5]);
    fua.flags = BLOCK_REQ_FUA;
    struct block_request *writes[] = {&w1, &barrier, &w0, &fua};
    for (unsigned i = 0; i < 4; ++i) { assert(block_queue_submit(&q, writes[i], 100)); }
    assert(block_queue_run(&q, 101, 16) == 4);
    assert(!strcmp(trace, "w300 f w20 w30 f") && disk[30][0] == 0xa5 && q.stats.flushes == 2);

    /* Invalid requests are refused without queueing. */
    struct block_request bad = request(BLOCK_OP_READ, DISK - 1, 2, buffers[0]);
    assert(!block_queue_submit(&q, &bad, 0) && block_queue_idle(&q) && !failures);
    printf(
        "PASS: block queue elevator order, read merging, deadline dispatch, flush barrier, FUA and completions "
        "(%llu dispatches, %llu merged).\n",
        (unsigned long long)q.stats.dispatches, (unsigned long long)q.stats.merged);
    return 0;
}
