/* Systematic crash consistency for OurFS v7 (kernel plan task 556).
 *
 * A workload of creates, appends, renames, truncates, overwrites, moves
 * and unlinks runs on a recording disk that logs every sector write and
 * every flush. Then, for every point in that log, the disk a power cut
 * would leave is rebuilt: every write before the last flush, plus either
 * all of the writes since it or a random subset of them (a disk may
 * persist unflushed writes in any order). Each image is recovered the way
 * the kernel mounts a volume (open, journal replay, resume), must pass
 * ourfs_v7_validate(), and its names and file contents must equal the
 * state after one of the operations: never a partial operation, and never
 * older than the last operation whose writes a flush made durable. */
#include "block.h"
#include "block_queue.h"
#include "ourfs_v7.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    SECTOR = 512,
    DISK_SECTORS = 8192,
    LOG_MAX = 40000,
    ROUND_OPS = 13,
    ROUNDS = 3,
    OPS = ROUND_OPS * ROUNDS,
    SUBSETS = 8,
    STATE_MAX = 1 << 18
};

struct event {
    uint32_t lba, epoch;
    unsigned char data[SECTOR];
};

static unsigned char live[DISK_SECTORS][SECTOR], flushed[DISK_SECTORS][SECTOR];
static struct event *events;
static unsigned event_count, epoch;
static bool recording;

static enum block_result live_read(void *context, uint64_t lba, unsigned char *data)
{
    (void)context;
    assert(lba < DISK_SECTORS);
    memcpy(data, live[lba], SECTOR);
    return BLOCK_OK;
}

static enum block_result live_write(void *context, uint64_t lba, const unsigned char *data)
{
    (void)context;
    assert(lba < DISK_SECTORS);
    memcpy(live[lba], data, SECTOR);
    if (recording) {
        assert(event_count < LOG_MAX);
        events[event_count].lba = (uint32_t)lba;
        events[event_count].epoch = epoch;
        memcpy(events[event_count++].data, data, SECTOR);
    }
    return BLOCK_OK;
}

static enum block_result live_flush(void *context)
{
    (void)context;
    if (recording) { ++epoch; }
    return BLOCK_OK;
}

/* A crash image: the flushed disk plus a small overlay of sectors that
 * survived the cut and of writes made while recovering. */
static struct {
    uint32_t lba;
    unsigned char data[SECTOR];
} overlay[LOG_MAX];
static unsigned overlay_count;

static unsigned char *overlay_find(uint64_t lba)
{
    for (unsigned i = overlay_count; i > 0; --i) {
        if (overlay[i - 1].lba == lba) { return overlay[i - 1].data; }
    }
    return NULL;
}

static enum block_result image_read(void *context, uint64_t lba, unsigned char *data)
{
    (void)context;
    if (lba >= DISK_SECTORS) { return BLOCK_IO; }
    const unsigned char *found = overlay_find(lba);
    memcpy(data, found ? found : flushed[lba], SECTOR);
    return BLOCK_OK;
}

static enum block_result image_write(void *context, uint64_t lba, const unsigned char *data)
{
    (void)context;
    if (lba >= DISK_SECTORS) { return BLOCK_IO; }
    unsigned char *found = overlay_find(lba);
    if (!found) {
        assert(overlay_count < LOG_MAX);
        overlay[overlay_count].lba = (uint32_t)lba;
        found = overlay[overlay_count++].data;
    }
    memcpy(found, data, SECTOR);
    return BLOCK_OK;
}

static enum block_result image_flush(void *context)
{
    (void)context;
    return BLOCK_OK;
}

static struct block_device live_disk = {
    .sectors = DISK_SECTORS, .capacity_known = true, .read = live_read, .write = live_write, .flush = live_flush};
static struct block_device image_disk = {
    .sectors = DISK_SECTORS, .capacity_known = true, .read = image_read, .write = image_write, .flush = image_flush};

static struct ourfs_v7_mutation work;
static unsigned char pattern[24000 + ROUNDS * 37];

/* The paths one round touches, under its own directory /rN, in a fixed
 * order for the state record. */
static const char *const names[] = {"", "/docs", "/docs/a", "/docs/b", "/docs/c", "/top", "/docs/sub", "/docs/sub/d"};
enum { NAMES = sizeof(names) / sizeof(*names) };
static char paths[ROUNDS][NAMES][32];

static void build_paths(void)
{
    for (unsigned r = 0; r < ROUNDS; ++r) {
        for (unsigned i = 0; i < NAMES; ++i) { snprintf(paths[r][i], sizeof(paths[r][i]), "/r%u%s", r, names[i]); }
    }
}

struct state {
    size_t bytes;
    unsigned char *data;
};

static void put(unsigned char *out, size_t *at, const void *data, size_t bytes)
{
    if (*at > STATE_MAX || bytes > STATE_MAX - *at) {
        fputs("state record too large\n", stderr);
        exit(1);
    }
    memcpy(out + *at, data, bytes);
    *at += bytes;
}

/* Serialize existence, kind, size and contents of every workload path. */
static struct state capture(const struct ourfs_v7_volume *v)
{
    static unsigned char buffer[STATE_MAX], file[sizeof(pattern)];
    size_t at = 0;
    for (unsigned i = 0; i < ROUNDS * NAMES; ++i) {
        const char *path = paths[i / NAMES][i % NAMES];
        bool directory = false;
        uint64_t bytes = 0;
        enum fs_result r = ourfs_v7_stat(v, path, &directory, &bytes);
        unsigned char kind = r == FS_OK ? (directory ? 2 : 1) : 0;
        put(buffer, &at, &kind, 1);
        if (kind != 1) { continue; }
        assert(bytes <= sizeof(file));
        size_t got = 0;
        assert(ourfs_v7_read(v, path, 0, file, (size_t)bytes, &got) == FS_OK && got == bytes);
        put(buffer, &at, &bytes, sizeof(bytes));
        put(buffer, &at, file, got);
    }
    struct state s = {.bytes = at, .data = malloc(at)};
    assert(s.data);
    memcpy(s.data, buffer, at);
    return s;
}

static bool equal_state(struct state a, struct state b)
{ return a.bytes == b.bytes && !memcmp(a.data, b.data, a.bytes); }

static void operation(const struct ourfs_v7_volume *v, unsigned step)
{
    static const unsigned char none[1];
    unsigned round = step / ROUND_OPS, s = round * 37;
    char (*p)[32] = paths[round];
    enum fs_result r = FS_OK;
    switch (step % ROUND_OPS) {
        case 0: r = ourfs_v7_mkdir(v, &work, p[0]); break;
        case 1: r = ourfs_v7_mkdir(v, &work, p[1]); break;
        case 2: r = ourfs_v7_replace(v, &work, p[2], 3000, 0, pattern + s, 3000, false); break;
        case 3: r = ourfs_v7_replace(v, &work, p[2], 7000, 3000, pattern + s + 101, 4000, true); break;
        case 4: r = ourfs_v7_rename(v, &work, p[2], p[3], false); break;
        case 5: r = ourfs_v7_replace(v, &work, p[4], 9000, 0, pattern + s + 7, 9000, false); break;
        case 6: r = ourfs_v7_replace(v, &work, p[3], 1000, 0, none, 0, true); break;
        case 7: r = ourfs_v7_unlink(v, &work, p[4], false); break;
        case 8: r = ourfs_v7_rename(v, &work, p[3], p[5], false); break;
        case 9: r = ourfs_v7_mkdir(v, &work, p[6]); break;
        case 10: r = ourfs_v7_replace(v, &work, p[7], 20000, 0, pattern + s + 3, 20000, false); break;
        case 11: r = ourfs_v7_replace(v, &work, p[7], 20000, 5000, pattern + s + 999, 3000, true); break;
        case 12: r = round + 1 < ROUNDS ? ourfs_v7_unlink(v, &work, p[7], false) : FS_OK; break;
        default: assert(!"step");
    }
    if (r != FS_OK) {
        fprintf(stderr, "workload step %u failed: %d\n", step, (int)r);
        exit(1);
    }
}

static uint32_t random_state = 0x9e3779b9u;
static uint32_t next_random(void)
{
    random_state ^= random_state << 13;
    random_state ^= random_state >> 17;
    random_state ^= random_state << 5;
    return random_state;
}

int main(int argc, char **argv)
{
    bool queued = argc == 2 && !strcmp(argv[1], "--queued");
    assert(argc == 1 || queued);
    struct block_queue live_queue, image_queue;
    if (queued) {
        block_queue_attach(&live_queue, &live_disk);
        block_queue_attach(&image_queue, &image_disk);
    }
    events = malloc(sizeof(*events) * LOG_MAX);
    assert(events);
    build_paths();
    for (size_t i = 0; i < sizeof(pattern); ++i) { pattern[i] = (unsigned char)(i * 131 + (i >> 8) * 7 + 11); }
    assert(ourfs_v7_format(&live_disk, 0, DISK_SECTORS, 32, OURFS_V7_CHECKED | OURFS_V7_OWNERS) == FS_OK);
    struct ourfs_v7_volume v;
    assert(ourfs_v7_volume_open(&v, &live_disk, 0) == FS_OK);
    memcpy(flushed, live, sizeof(live));

    /* Record the workload and the state after every operation. */
    struct state states[OPS + 1];
    unsigned last_write[OPS + 1];
    states[0] = capture(&v);
    recording = true;
    for (unsigned step = 0; step < OPS; ++step) {
        operation(&v, step);
        states[step + 1] = capture(&v);
        last_write[step + 1] = event_count;
    }
    recording = false;
    unsigned flushes = epoch;

    /* Replay every crash point. The flushed image advances as epochs end. */
    unsigned points = 0, applied = 0;
    size_t workspace_bytes = 0;
    void *workspace = NULL;
    for (unsigned cut = 0; cut <= event_count; ++cut) {
        unsigned cut_epoch = cut ? events[cut - 1].epoch : 0;
        if (cut && cut < event_count && events[cut].epoch == cut_epoch) {
            /* Every point is tested, but the flushed image only moves on at
             * an epoch boundary; within one, the overlay carries the rest. */
        }
        while (applied < cut && events[applied].epoch < cut_epoch) {
            memcpy(flushed[events[applied].lba], events[applied].data, SECTOR);
            ++applied;
        }
        /* The oldest state allowed: every operation whose last write precedes
         * a flush that happened before the cut. The newest: operations that
         * had started writing by the cut. */
        unsigned oldest = 0, newest = 0;
        for (unsigned k = 1; k <= OPS; ++k) {
            if (last_write[k] && last_write[k] <= cut && events[last_write[k] - 1].epoch < cut_epoch) { oldest = k; }
            if (last_write[k - 1] < cut || (k == 1 && cut)) { newest = k; }
        }
        if (cut == event_count) { oldest = newest = OPS; }
        for (unsigned variant = 0; variant <= SUBSETS; ++variant) {
            overlay_count = 0;
            for (unsigned i = applied; i < cut; ++i) {
                if (variant && (next_random() & 1)) { continue; }
                image_write(NULL, events[i].lba, events[i].data);
            }
            struct ourfs_v7_volume recovered;
            enum fs_result r = ourfs_v7_volume_open(&recovered, &image_disk, 0);
            if (r == FS_OK) { r = ourfs_v7_replay(&recovered.journal); }
            if (r == FS_OK) { r = ourfs_v7_resume(&recovered, &work); }
            if (r == FS_OK) {
                size_t needed = ourfs_v7_workspace(&recovered);
                if (needed > workspace_bytes) {
                    free(workspace);
                    workspace = malloc(needed);
                    workspace_bytes = needed;
                    assert(workspace);
                }
                r = ourfs_v7_validate(&recovered, workspace, needed);
            }
            if (r != FS_OK) {
                fprintf(stderr, "FAIL: crash after write %u (variant %u) does not recover: %d\n", cut, variant, (int)r);
                return 1;
            }
            struct state got = capture(&recovered);
            bool matched = false;
            for (unsigned k = oldest; k <= newest && !matched; ++k) { matched = equal_state(got, states[k]); }
            if (!matched) {
                fprintf(
                    stderr, "FAIL: crash after write %u (variant %u) left a state outside operations %u-%u\n", cut,
                    variant, oldest, newest);
                return 1;
            }
            free(got.data);
            ++points;
            if (cut == event_count || cut == 0) { break; }
        }
    }
    printf(
        "PASS: OurFS v7 recovered %u crash images (%u writes, %u flushes, %u operations) to a whole operation's "
        "state, never older than the last flushed one.\n",
        points, event_count, flushes, OPS);
    if (queued) {
        assert(
            live_queue.stats.fua_writes && live_queue.stats.submitted == live_queue.stats.completed &&
            image_queue.stats.submitted == image_queue.stats.completed);
        printf(
            "PASS: queued recovery exercised %llu durable log publications.\n",
            (unsigned long long)live_queue.stats.fua_writes);
    }
    return 0;
}
