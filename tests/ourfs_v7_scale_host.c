#include "host_assert.h"
#include "ourfs_v7.h"
#include "sha256.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum {
    SECTOR = 512,
    SMALL_BYTES = 8 * 1024 * 1024,
    STREAM_BYTES = 192 * 1024 * 1024,
    CHUNK = 64 * 1024,
    FILES = 10000
};
struct media {
    unsigned char *bytes;
    size_t size;
    uint64_t reads, limited_lba;
    unsigned steps, cut, reads_left;
    bool dead, limit_reads;
};
static struct ourfs_v7_mutation work;

static enum block_result read_sector(void *context, uint64_t lba, unsigned char *output)
{
    struct media *m = context;
    if (m->dead || lba >= m->size / SECTOR) { return BLOCK_IO; }
    if (m->limit_reads && lba == m->limited_lba) {
        if (!m->reads_left) { return BLOCK_IO; }
        --m->reads_left;
    }
    ++m->reads;
    memcpy(output, m->bytes + lba * SECTOR, SECTOR);
    return BLOCK_OK;
}

static enum block_result step(struct media *m)
{
    if (m->dead || ++m->steps == m->cut) {
        m->dead = true;
        return BLOCK_IO;
    }
    return BLOCK_OK;
}

static enum block_result write_sector(void *context, uint64_t lba, const unsigned char *input)
{
    struct media *m = context;
    if (lba >= m->size / SECTOR || step(m) != BLOCK_OK) { return BLOCK_IO; }
    memcpy(m->bytes + lba * SECTOR, input, SECTOR);
    return BLOCK_OK;
}

static enum block_result flush(void *context) { return step(context); }

static void
prepare(struct media *m, struct block_device *device, struct ourfs_v7_volume *volume, size_t bytes, unsigned features)
{
    *m = (struct media){.bytes = calloc(1, bytes), .size = bytes};
    assert(m->bytes);
    *device = (struct block_device){
        .sectors = bytes / SECTOR,
        .capacity_known = true,
        .read = read_sector,
        .write = write_sector,
        .flush = flush,
        .context = m};
    assert(ourfs_v7_format(device, 0, device->sectors, 32, features) == FS_OK);
    assert(ourfs_v7_volume_open(volume, device, 0) == FS_OK);
}

static void validate(const struct ourfs_v7_volume *v)
{
    size_t needed = ourfs_v7_workspace(v);
    void *workspace = malloc(needed);
    assert(needed && workspace);
    assert(ourfs_v7_validate(v, workspace, needed) == FS_OK);
    free(workspace);
}

static void reopen(struct media *m, struct block_device *d, struct ourfs_v7_volume *v)
{
    m->cut = m->steps = 0;
    m->dead = false;
    assert(ourfs_v7_volume_open(v, d, 0) == FS_OK);
    assert(ourfs_v7_replay(&v->journal) == FS_OK);
    assert(ourfs_v7_resume(v, &work) == FS_OK);
}

static void wide_file_recovery(void)
{
    const uint64_t high = UINT64_C(1) << 32, limit = OURFS_V7_WIDE_WRITE_MAX;
    const unsigned standard = OURFS_V7_CHECKED | OURFS_V7_PATH_COW;
    struct media m;
    struct block_device d;
    struct ourfs_v7_volume v;
    prepare(&m, &d, &v, SMALL_BYTES, standard);
    assert(ourfs_v7_replace(&v, &work, "/wide", high + 2, high, "ab", 2, false) == FS_FILE_TOO_LARGE);
    assert(ourfs_v7_format(&d, 0, d.sectors, 32, OURFS_V7_CHECKED | OURFS_V7_WIDE_FILES) == FS_UNSUPPORTED);
    assert(ourfs_v7_format(&d, 0, d.sectors, 32, standard | OURFS_V7_WIDE_FILES) == FS_OK);
    reopen(&m, &d, &v);
    assert(ourfs_v7_write_limit(&v) == limit);
    assert(ourfs_v7_replace(&v, &work, "/wide", limit, high - 2, "abcd", 4, false) == FS_OK);
    assert(ourfs_v7_replace(&v, &work, "/wide", limit + 1, limit, "x", 1, true) == FS_FILE_TOO_LARGE);
    unsigned id;
    assert(ourfs_v7_file_id(&v, "/wide", &id) == FS_OK);
    assert(ourfs_v7_patch_inode(&v, &work, id, limit, limit - 1, "z", 1) == FS_OK);
    assert(ourfs_v7_reflink(&v, &work, "/wide", "/clone") == FS_OK);
    validate(&v);

    unsigned char *baseline = malloc(m.size);
    assert(baseline);
    memcpy(baseline, m.bytes, m.size);
    unsigned cuts = 0;
    for (unsigned cut = 1;; ++cut) {
        memcpy(m.bytes, baseline, m.size);
        m.steps = 0;
        m.cut = cut;
        enum fs_result r = ourfs_v7_patch_inode(&v, &work, id, limit, high, "XY", 2);
        bool interrupted = r != FS_OK;
        assert(!interrupted || (r == FS_IO && m.dead));
        reopen(&m, &d, &v);
        validate(&v);
        unsigned char bytes[8];
        size_t count;
        assert(ourfs_v7_read(&v, "/wide", high - 2, bytes, 4, &count) == FS_OK && count == 4);
        assert(!memcmp(bytes, "abXY", 4) || (interrupted && !memcmp(bytes, "abcd", 4)));
        assert(ourfs_v7_read(&v, "/clone", high - 2, bytes, 4, &count) == FS_OK && count == 4);
        assert(!memcmp(bytes, "abcd", 4));
        assert(ourfs_v7_read(&v, "/wide", limit - 2, bytes, sizeof(bytes), &count) == FS_OK && count == 2);
        assert(!bytes[0] && bytes[1] == 'z');
        if (!interrupted) { break; }
        ++cuts;
        assert(cuts < 256);
    }
    free(baseline);
    struct ourfs_v7_scrub scrub_at_tail = {.inode = id, .offset = limit - 4096};
    unsigned char block[4096];
    assert(ourfs_v7_scrub_step(&v, &scrub_at_tail, block) == FS_OK);
    scrub_at_tail.inode = id;
    scrub_at_tail.offset = limit - 4096;
    assert(ourfs_v7_scrub_step(&v, &scrub_at_tail, block) == FS_OK && scrub_at_tail.inode == id + 1);
    assert(block[sizeof(block) - 1] == 'z');
    assert(ourfs_v7_patch_inode(&v, &work, id, high - 1, 0, NULL, 0) == FS_OK);
    validate(&v);
    assert(ourfs_v7_unlink(&v, &work, "/wide", false) == FS_OK);
    assert(ourfs_v7_unlink(&v, &work, "/clone", false) == FS_OK);
    validate(&v);
    struct ourfs_v7_space space;
    assert(ourfs_v7_space_info(&v, &space) == FS_OK && !space.allocated);
    free(m.bytes);
    printf("PASS: 8 GiB sparse bounds, 4 GiB crossing, wide reflink, scrub, trim, and %u journal cuts.\n", cuts);
}

enum { LAYOUT_BLOCKS = 256 };
struct layout {
    uint64_t physical[LAYOUT_BLOCKS];
    unsigned blocks;
};

static void record_layout(unsigned inode, uint64_t physical, uint64_t logical, bool data, void *context)
{
    (void)inode;
    struct layout *l = context;
    if (!data) { return; }
    assert(logical < LAYOUT_BLOCKS);
    l->physical[logical] = physical;
    if (logical + 1 > l->blocks) { l->blocks = (unsigned)logical + 1; }
}

/* Physical runs in logical order, after checking that each full leaf is one run. */
static unsigned layout_runs(struct ourfs_v7_volume *v, const char *path, unsigned blocks, bool leaves_contiguous)
{
    unsigned id, failed;
    struct layout l = {0};
    assert(ourfs_v7_file_id(v, path, &id) == FS_OK);
    assert(ourfs_v7_inspect(v, id, record_layout, &l, &failed) == FS_OK && l.blocks == blocks);
    unsigned runs = 1, scattered = 0;
    for (unsigned i = 1; i < blocks; ++i) {
        bool next = l.physical[i] == l.physical[i - 1] + 1;
        runs += !next;
        scattered += !next && i % OURFS_V7_LEAF_ROWS;
    }
    assert(leaves_contiguous ? !scattered : scattered != 0);
    return runs;
}

static void fill_pattern(unsigned char *bytes, size_t size, unsigned seed)
{
    for (size_t i = 0; i < size; ++i) { bytes[i] = (unsigned char)(1 + (i * 7 + seed) % 251); }
}

static void check_contents(struct ourfs_v7_volume *v, const char *path, const unsigned char *expected, size_t size)
{
    static unsigned char observed[LAYOUT_BLOCKS * 4096];
    size_t count;
    assert(size <= sizeof(observed));
    assert(ourfs_v7_read(v, path, 0, observed, size, &count) == FS_OK && count == size);
    assert(!memcmp(observed, expected, size));
}

/* Task 568: on a wide volume a dense write reserves each fresh leaf's data
 * blocks as one run, so one-block holes left by deletions do not scatter a
 * large file, and appends continue after the file's previous root. */
static void dense_leaves_stay_contiguous(void)
{
    enum { HOLES = 12, DENSE = 128, APPENDS = 8, CHUNK_BLOCKS = 16 };
    const unsigned wide = OURFS_V7_CHECKED | OURFS_V7_PATH_COW | OURFS_V7_WIDE_FILES;
    struct media m;
    struct block_device d;
    struct ourfs_v7_volume v;
    prepare(&m, &d, &v, SMALL_BYTES, wide);
    unsigned char small[4096];
    char name[16];
    for (unsigned i = 0; i < HOLES * 2; ++i) {
        fill_pattern(small, sizeof(small), i);
        snprintf(name, sizeof(name), "/h%02u", i);
        assert(ourfs_v7_replace(&v, &work, name, sizeof(small), 0, small, sizeof(small), false) == FS_OK);
    }
    for (unsigned i = 0; i < HOLES * 2; i += 2) {
        snprintf(name, sizeof(name), "/h%02u", i);
        assert(ourfs_v7_unlink(&v, &work, name, false) == FS_OK);
    }
    static unsigned char dense[DENSE * 4096];
    fill_pattern(dense, sizeof(dense), 1);
    assert(ourfs_v7_replace(&v, &work, "/dense", sizeof(dense), 0, dense, sizeof(dense), false) == FS_OK);
    unsigned dense_runs = layout_runs(&v, "/dense", DENSE, true);

    /* The kernel's writeback appends in chunks: each fresh leaf is a run too. */
    static unsigned char appended[APPENDS * CHUNK_BLOCKS * 4096];
    fill_pattern(appended, sizeof(appended), 2);
    const size_t chunk = CHUNK_BLOCKS * 4096;
    assert(ourfs_v7_replace(&v, &work, "/append", 0, 0, NULL, 0, false) == FS_OK);
    for (unsigned i = 0; i < APPENDS; ++i) {
        assert(
            ourfs_v7_replace(&v, &work, "/append", (i + 1) * chunk, i * chunk, appended + i * chunk, chunk, true) ==
            FS_OK);
    }
    unsigned append_runs = layout_runs(&v, "/append", APPENDS * CHUNK_BLOCKS, true);
    validate(&v);
    reopen(&m, &d, &v);
    validate(&v);
    check_contents(&v, "/dense", dense, sizeof(dense));
    check_contents(&v, "/append", appended, sizeof(appended));
    free(m.bytes);

    /* Fill a small volume with 3-block files, then free every other one: no
     * free range is a whole leaf long, yet a dense leaf still fits block by block. */
    prepare(&m, &d, &v, 512 * 1024, wide);
    static unsigned char filler[3 * 4096];
    unsigned files = 0;
    enum fs_result r;
    for (;;) {
        fill_pattern(filler, sizeof(filler), files);
        snprintf(name, sizeof(name), "/f%03u", files);
        r = ourfs_v7_replace(&v, &work, name, sizeof(filler), 0, filler, sizeof(filler), false);
        if (r != FS_OK) { break; }
        ++files;
    }
    assert(r == FS_NO_SPACE && files > 8);
    for (unsigned i = 0; i < files; i += 2) {
        snprintf(name, sizeof(name), "/f%03u", i);
        assert(ourfs_v7_unlink(&v, &work, name, false) == FS_OK);
    }
    fill_pattern(dense, OURFS_V7_LEAF_ROWS * 4096, 3);
    assert(
        ourfs_v7_replace(&v, &work, "/last", OURFS_V7_LEAF_ROWS * 4096, 0, dense, OURFS_V7_LEAF_ROWS * 4096, false) ==
        FS_OK);
    (void)layout_runs(&v, "/last", OURFS_V7_LEAF_ROWS, false);
    validate(&v);
    reopen(&m, &d, &v);
    check_contents(&v, "/last", dense, OURFS_V7_LEAF_ROWS * 4096);
    validate(&v);
    free(m.bytes);
    printf(
        "PASS: wide dense writes kept every 8-block leaf contiguous: %u KiB in %u runs past %u holes, %u KiB of "
        "appends in %u runs; a full volume still stored a leaf in holes shorter than a leaf.\n",
        DENSE * 4, dense_runs, HOLES, APPENDS * CHUNK_BLOCKS * 4, append_runs);
}

static void count_entry(const char *name, bool directory, size_t bytes, void *ctx)
{
    assert(name[0] == 'n' && !directory && !bytes);
    ++*(unsigned *)ctx;
}

static void entry_name(char path[40], unsigned n) { snprintf(path, 40, "/many/n%05u", n); }

static void create_name(struct ourfs_v7_volume *v, unsigned n)
{
    char path[40];
    entry_name(path, n);
    assert(ourfs_v7_replace(v, &work, path, 0, 0, NULL, 0, false) == FS_OK);
}

static void sparse_growth_uses_current_quota_state(void)
{
    struct media m;
    struct block_device d;
    struct ourfs_v7_volume v;
    prepare(&m, &d, &v, SMALL_BYTES, OURFS_V7_CHECKED | OURFS_V7_OWNERS | OURFS_V7_PATH_COW | OURFS_V7_LARGE_INDEX);
    assert(ourfs_v7_mkdir(&v, &work, "/dir") == FS_OK);
    assert(ourfs_v7_replace(&v, &work, "/dir/file", 0, 0, NULL, 0, false) == FS_OK);
    unsigned id;
    assert(ourfs_v7_file_id(&v, "/dir/file", &id) == FS_OK);
    /* The sparse inode patch already reads the root at transaction entry. */
    m.limited_lba = v.first + v.inodes * OURFS_V7_BLOCK_SECTORS;
    m.reads_left = 1;
    m.limit_reads = true;
    assert(ourfs_v7_patch_inode(&v, &work, id, 34 * 4096, 0, NULL, 0) == FS_OK);
    m.limit_reads = false;
    struct ourfs_v7_quota quota = {.max_blocks = 34};
    assert(ourfs_v7_quota(&v, &work, "/dir", &quota, true) == FS_OK);
    assert(ourfs_v7_patch_inode(&v, &work, id, 35 * 4096, 0, NULL, 0) == FS_NO_SPACE);
    validate(&v);
    free(m.bytes);
}

static void large_index(void)
{
    struct media m;
    struct block_device d;
    struct ourfs_v7_volume v;
    struct fs_metadata stat;
    prepare(&m, &d, &v, SMALL_BYTES, OURFS_V7_CHECKED | OURFS_V7_OWNERS);
    assert(ourfs_v7_mkdir(&v, &work, "/many") == FS_OK);
    for (unsigned n = 0; n < 1024; ++n) { create_name(&v, n); }
    m.reads = 0;
    assert(ourfs_v7_metadata(&v, "/many/n01023", &stat) == FS_OK);
    uint64_t before = m.reads;
    free(m.bytes);

    unsigned features = OURFS_V7_CHECKED | OURFS_V7_OWNERS | OURFS_V7_PATH_COW | OURFS_V7_LARGE_INDEX;
    prepare(&m, &d, &v, SMALL_BYTES, features);
    assert(ourfs_v7_mkdir(&v, &work, "/many") == FS_OK);
    assert(ourfs_v7_mkdir(&v, &work, "/other") == FS_OK);
    for (unsigned n = 0; n < 4461; ++n) { create_name(&v, n); }
    assert(ourfs_v7_total_inodes(&v) == 4464);
    unsigned char *baseline = malloc(m.size);
    assert(baseline);
    memcpy(baseline, m.bytes, m.size);
    for (unsigned cut = 1; cut <= 27; ++cut) {
        memcpy(m.bytes, baseline, m.size);
        m.steps = 0;
        m.cut = cut;
        enum fs_result r = ourfs_v7_replace(&v, &work, "/many/n04461", 0, 0, NULL, 0, false);
        assert(r == FS_OK || r == FS_IO);
        reopen(&m, &d, &v);
        validate(&v);
        r = ourfs_v7_metadata(&v, "/many/n04461", &stat);
        assert(r == FS_NOT_FOUND || (r == FS_OK && stat.inode == 4465));
    }
    memcpy(m.bytes, baseline, m.size);
    free(baseline);
    for (unsigned n = 4461; n < FILES; ++n) { create_name(&v, n); }
    reopen(&m, &d, &v);
    validate(&v);
    m.reads = 0;
    assert(ourfs_v7_metadata(&v, "/many/n01023", &stat) == FS_OK);
    printf(
        "PASS: indexed lookup read %llu sectors versus %llu for the legacy scan.\n", (unsigned long long)m.reads,
        (unsigned long long)before);
    assert(m.reads * 8 < before);
    unsigned listed = 0, cursor = 0;
    while (ourfs_v7_next(&v, "/many", &cursor, count_entry, &listed) == FS_OK) {}
    assert(listed == FILES);
    listed = 0;
    cursor = 2;
    bool done = false;
    unsigned pages = 0;
    clock_t start_time = clock();
    while (!done) {
        unsigned start = cursor, previous = listed;
        assert(ourfs_v7_dir_page(&v, "/many", &cursor, 127, &done, count_entry, &listed) == FS_OK);
        assert(cursor > start && cursor - start <= 127 && listed - previous <= 127);
        ++pages;
    }
    assert(listed == FILES);
    printf(
        "PASS: %u entries in %u pages, 127 inode slots per page, one %u-byte inode buffer, %.1f ms CPU.\n", listed,
        pages, (unsigned)OURFS_V7_SECTOR, 1000.0 * (clock() - start_time) / CLOCKS_PER_SEC);
    assert(ourfs_v7_mkdir(&v, &work, "/many/n09999") == FS_EXISTS);
    baseline = malloc(m.size);
    assert(baseline);
    memcpy(baseline, m.bytes, m.size);
    for (unsigned cut = 1; cut <= 13; ++cut) {
        memcpy(m.bytes, baseline, m.size);
        m.steps = 0;
        m.cut = cut;
        enum fs_result move = ourfs_v7_rename(&v, &work, "/many/n09999", "/other/moved", false);
        assert(move == FS_OK || move == FS_IO);
        reopen(&m, &d, &v);
        validate(&v);
        bool old = ourfs_v7_metadata(&v, "/many/n09999", &stat) == FS_OK;
        assert(ourfs_v7_metadata(&v, "/other/moved", &stat) == (old ? FS_NOT_FOUND : FS_OK));
    }
    memcpy(m.bytes, baseline, m.size);
    free(baseline);
    assert(ourfs_v7_rename(&v, &work, "/many/n09999", "/other/moved", false) == FS_OK);
    assert(ourfs_v7_metadata(&v, "/many/n09999", &stat) == FS_NOT_FOUND);
    assert(ourfs_v7_metadata(&v, "/other/moved", &stat) == FS_OK);
    unsigned high = ourfs_v7_total_inodes(&v);
    assert(ourfs_v7_unlink(&v, &work, "/other/moved", false) == FS_OK);
    for (unsigned n = FILES - 1; n > FILES - 64;) {
        char path[40];
        entry_name(path, --n);
        assert(ourfs_v7_unlink(&v, &work, path, false) == FS_OK);
    }
    assert(ourfs_v7_total_inodes(&v) < high);
    reopen(&m, &d, &v);
    validate(&v);
    puts(
        "PASS: 10,000 indexed entries, readdir, cross-directory rename cuts, inode growth cuts and trailing block reclamation.");
    free(m.bytes);
}

static void snapshot_remove(void)
{
    struct media m;
    struct block_device d;
    struct ourfs_v7_volume v;
    struct fs_metadata stat;
    prepare(&m, &d, &v, SMALL_BYTES, OURFS_V7_CHECKED | OURFS_V7_OWNERS | OURFS_V7_PATH_COW | OURFS_V7_LARGE_INDEX);
    assert(ourfs_v7_mkdir(&v, &work, "/source") == FS_OK);
    for (unsigned n = 0; n < 27; ++n) {
        char path[40];
        snprintf(path, sizeof(path), "/source/child%02u", n);
        assert(ourfs_v7_replace(&v, &work, path, 4, 0, "link", 4, false) == FS_OK);
    }
    assert(ourfs_v7_snapshot(&v, &work, "/source", "/snapshot") == FS_OK);
    assert(ourfs_v7_reflink(&v, &work, "/snapshot/child00", "/survivor") == FS_OK);
    assert(ourfs_v7_replace(&v, &work, "/snapshot/child00", 4, 0, "edit", 4, true) == FS_OK);
    validate(&v);
    unsigned char *baseline = malloc(m.size);
    assert(baseline);
    memcpy(baseline, m.bytes, m.size);
    for (unsigned cut = 1; cut <= 220; ++cut) {
        memcpy(m.bytes, baseline, m.size);
        m.steps = 0;
        m.cut = cut;
        enum fs_result r = ourfs_v7_snapshot_remove(&v, &work, "/snapshot");
        assert(r == FS_OK || r == FS_IO);
        reopen(&m, &d, &v);
        validate(&v);
        r = ourfs_v7_metadata(&v, "/snapshot", &stat);
        if (r == FS_OK) {
            assert(ourfs_v7_metadata(&v, "/snapshot/child26", &stat) == FS_OK);
        } else {
            assert(r == FS_NOT_FOUND);
        }
        unsigned char out[4];
        size_t n;
        assert(ourfs_v7_read(&v, "/survivor", 0, out, 4, &n) == FS_OK && n == 4 && !memcmp(out, "link", 4));
    }
    puts("PASS: 220 snapshot-removal cut points, atomic detach, resumed reclamation and intact live reflinks.");
    free(baseline);
    free(m.bytes);
}

static void fourth_inode_group(void)
{
    struct media m;
    struct block_device d;
    struct ourfs_v7_volume v;
    prepare(&m, &d, &v, 16 * 1024 * 1024, OURFS_V7_CHECKED | OURFS_V7_PATH_COW | OURFS_V7_LARGE_INDEX);
    assert(ourfs_v7_mkdir(&v, &work, "/many") == FS_OK);
    for (unsigned n = 0; n < 16384; ++n) { create_name(&v, n); }
    reopen(&m, &d, &v);
    validate(&v);
    struct fs_metadata info;
    assert(ourfs_v7_metadata(&v, "/many/n16383", &info) == FS_OK && info.inode > 16384);
    assert(ourfs_v7_unlink(&v, &work, "/many/n16383", false) == FS_OK);
    reopen(&m, &d, &v);
    validate(&v);
    assert(ourfs_v7_metadata(&v, "/many/n16383", &info) == FS_NOT_FOUND);
    free(m.bytes);
    puts("PASS: 16,384 files grew the fourth inode group and survived reopen and validation.");
}

static void streamed_publication_recovery(void)
{
    struct media m;
    struct block_device d;
    struct ourfs_v7_volume v;
    prepare(&m, &d, &v, SMALL_BYTES, OURFS_V7_CHECKED | OURFS_V7_PATH_COW | OURFS_V7_LARGE_INDEX);
    unsigned id;
    uint64_t size;
    unsigned char data[CHUNK];
    memset(data, 0xa7, sizeof(data));
    assert(ourfs_v7_stage_file(&v, &work, "/copy", false, &id, &size) == FS_OK && !size);
    assert(ourfs_v7_patch_inode(&v, &work, id, sizeof(data), 0, data, sizeof(data)) == FS_OK);
    struct fs_metadata info;
    assert(ourfs_v7_metadata(&v, "/copy", &info) == FS_NOT_FOUND);

    unsigned char *baseline = malloc(m.size);
    assert(baseline);
    memcpy(baseline, m.bytes, m.size);
    for (unsigned cut = 1; cut <= 24; ++cut) {
        memcpy(m.bytes, baseline, m.size);
        m.steps = 0;
        m.cut = cut;
        enum fs_result r = ourfs_v7_publish_file(&v, &work, "/copy", id, false);
        assert(r == FS_OK || r == FS_IO);
        reopen(&m, &d, &v);
        validate(&v);
        assert(ourfs_v7_reap_all(&v, &work) == FS_OK);
        validate(&v);
        r = ourfs_v7_metadata(&v, "/copy", &info);
        assert(r == FS_NOT_FOUND || (r == FS_OK && info.bytes == sizeof(data)));
        if (r == FS_OK) {
            unsigned char readback[CHUNK];
            size_t count;
            assert(ourfs_v7_read(&v, "/copy", 0, readback, sizeof(readback), &count) == FS_OK);
            assert(count == sizeof(data) && !memcmp(readback, data, sizeof(data)));
        }
    }
    free(baseline);
    free(m.bytes);
    puts("PASS: staged stream was absent or complete across 24 publication cuts.");
}

static void streamed_file(void)
{
    struct media m;
    struct block_device d;
    struct ourfs_v7_volume v;
    prepare(&m, &d, &v, STREAM_BYTES, OURFS_V7_CHECKED | OURFS_V7_OWNERS | OURFS_V7_PATH_COW | OURFS_V7_LARGE_INDEX);
    static unsigned char chunk[CHUNK], observed[CHUNK];
    struct sha256 expected, actual;
    sha256_init(&expected);
    assert(ourfs_v7_replace(&v, &work, "/large", 0, 0, NULL, 0, false) == FS_OK);
    for (unsigned off = 0; off < OURFS_V7_WRITE_MAX; off += CHUNK) {
        memset(chunk, (int)(1 + (off / CHUNK) % 251), sizeof(chunk));
        assert(ourfs_v7_replace(&v, &work, "/large", off + CHUNK, off, chunk, sizeof(chunk), true) == FS_OK);
        if (off == 0) { memcpy(chunk + 33, "patched", 7); }
        sha256_update(&expected, chunk, sizeof(chunk));
    }
    assert(ourfs_v7_replace(&v, &work, "/large", OURFS_V7_WRITE_MAX, 33, "patched", 7, true) == FS_OK);
    for (unsigned cut = 1; cut <= 25; ++cut) {
        m.steps = 0;
        m.cut = cut;
        enum fs_result result = ourfs_v7_replace(&v, &work, "/large", OURFS_V7_WRITE_MAX, 33, "updated", 7, true);
        assert(result == FS_OK || result == FS_IO);
        reopen(&m, &d, &v);
        size_t count;
        assert(
            ourfs_v7_read(&v, "/large", 33, observed, 7, &count) == FS_OK && count == 7 &&
            (!memcmp(observed, "patched", 7) || !memcmp(observed, "updated", 7)));
        assert(ourfs_v7_replace(&v, &work, "/large", OURFS_V7_WRITE_MAX, 33, "patched", 7, true) == FS_OK);
    }
    assert(
        ourfs_v7_replace(&v, &work, "/sparse", OURFS_V7_WRITE_MAX, OURFS_V7_WRITE_MAX - 4, "tail", 4, false) == FS_OK);
    assert(ourfs_v7_replace(&v, &work, "/sparse", OURFS_V7_WRITE_MAX - 2, 0, NULL, 0, true) == FS_OK);
    assert(ourfs_v7_replace(&v, &work, "/sparse", OURFS_V7_WRITE_MAX, 0, NULL, 0, true) == FS_OK);
    reopen(&m, &d, &v);
    validate(&v);
    sha256_init(&actual);
    for (unsigned off = 0; off < OURFS_V7_WRITE_MAX; off += CHUNK) {
        size_t bytes;
        assert(
            ourfs_v7_read(&v, "/large", off, observed, sizeof(observed), &bytes) == FS_OK && bytes == sizeof(observed));
        sha256_update(&actual, observed, bytes);
    }
    unsigned char a[32], b[32];
    size_t bytes;
    sha256_final(&expected, a);
    sha256_final(&actual, b);
    assert(!memcmp(a, b, sizeof(a)));
    assert(
        ourfs_v7_read(&v, "/sparse", OURFS_V7_WRITE_MAX - 4, observed, 4, &bytes) == FS_OK && bytes == 4 &&
        !memcmp(observed, "ta\0\0", 4));
    unsigned middle = OURFS_V7_WRITE_MAX / 2;
    assert(ourfs_v7_replace(&v, &work, "/large", middle, 0, NULL, 0, true) == FS_OK);
    assert(ourfs_v7_replace(&v, &work, "/large", OURFS_V7_WRITE_MAX, 0, NULL, 0, true) == FS_OK);
    assert(
        ourfs_v7_read(&v, "/large", middle, observed, sizeof(observed), &bytes) == FS_OK && bytes == sizeof(observed));
    memset(chunk, 0, sizeof(chunk));
    assert(!memcmp(observed, chunk, sizeof(chunk)));
    validate(&v);
    puts("PASS: dense and sparse 128 MiB files, 25 positioned write cuts, truncate/regrow and reopened SHA-256.");
    free(m.bytes);
}

static void orphan_recovery(void)
{
    struct media m;
    struct block_device d;
    struct ourfs_v7_volume v;
    unsigned id, other;
    size_t bytes;
    char content[4];
    prepare(&m, &d, &v, SMALL_BYTES, OURFS_V7_CHECKED | OURFS_V7_PATH_COW | OURFS_V7_LARGE_INDEX);
    assert(ourfs_v7_replace(&v, &work, "/live", 3, 0, "old", 3, false) == FS_OK);
    assert(ourfs_v7_file_id(&v, "/live", &id) == FS_OK);
    assert(ourfs_v7_unlink_open(&v, &work, "/live", false, true) == FS_OK);
    assert(ourfs_v7_file_id(&v, "/live", &other) == FS_NOT_FOUND);
    assert(ourfs_v7_replace(&v, &work, "/live", 3, 0, "new", 3, false) == FS_OK);
    assert(ourfs_v7_file_id(&v, "/live", &other) == FS_OK && other != id);
    assert(ourfs_v7_read_inode(&v, id, 0, content, 3, &bytes) == FS_OK && bytes == 3 && !memcmp(content, "old", 3));
    assert(ourfs_v7_patch_inode(&v, &work, id, 3, 2, "!", 1) == FS_OK);
    validate(&v);
    struct ourfs_v7_space before, after;
    assert(ourfs_v7_space_info(&v, &before) == FS_OK);
    reopen(&m, &d, &v);
    assert(ourfs_v7_reap_all(&v, &work) == FS_OK);
    assert(ourfs_v7_reap_all(&v, &work) == FS_OK);
    assert(ourfs_v7_space_info(&v, &after) == FS_OK && after.allocated < before.allocated);
    assert(ourfs_v7_read(&v, "/live", 0, content, 3, &bytes) == FS_OK && bytes == 3 && !memcmp(content, "new", 3));
    validate(&v);
    puts("PASS: an open unlinked inode survives name reuse and is reclaimed after replay.");
    free(m.bytes);
}

struct scrub_target {
    uint64_t block;
};

static void scrub_target_block(unsigned inode, uint64_t physical, uint64_t logical, bool data, void *context)
{
    (void)inode;
    if (data && logical == 8) { ((struct scrub_target *)context)->block = physical; }
}

static void scrub(void)
{
    struct media m;
    struct block_device d;
    struct ourfs_v7_volume v;
    prepare(&m, &d, &v, SMALL_BYTES, OURFS_V7_CHECKED | OURFS_V7_PATH_COW);
    static unsigned char payload[9 * 4096];
    memset(payload, 0x41, sizeof(payload));
    assert(ourfs_v7_replace(&v, &work, "/sample", sizeof(payload), 0, payload, sizeof(payload), false) == FS_OK);
    struct scrub_target target = {0};
    unsigned first;
    assert(ourfs_v7_inspect(&v, 2, scrub_target_block, &target, &first) == FS_OK && target.block);
    unsigned char block[4096];
    struct ourfs_v7_scrub cursor = {0};
    unsigned writes = m.steps;
    while (!cursor.done) { assert(ourfs_v7_scrub_step(&v, &cursor, block) == FS_OK); }
    assert(m.steps == writes);

    m.bytes[target.block * 4096] ^= 1;
    cursor = (struct ourfs_v7_scrub){0};
    for (unsigned i = 0; i < 9; ++i) { assert(ourfs_v7_scrub_step(&v, &cursor, block) == FS_OK); }
    assert(ourfs_v7_scrub_step(&v, &cursor, block) == FS_CORRUPT);
    assert(cursor.inode == 2 && cursor.offset == 8 * 4096 && !strcmp(cursor.name, "sample"));
    assert(cursor.failed_block == target.block && m.steps == writes);
    free(m.bytes);
    puts("PASS: resumable v7 scrub detected a corrupt block in the secondary extent leaf.");
}

static void near_full(void)
{
    struct media m;
    struct block_device d;
    struct ourfs_v7_volume v;
    prepare(&m, &d, &v, 256 * 1024, OURFS_V7_CHECKED | OURFS_V7_PATH_COW | OURFS_V7_LARGE_INDEX);
    assert(ourfs_v7_mkdir(&v, &work, "/live") == FS_OK);
    assert(ourfs_v7_replace(&v, &work, "/live/seed", 3, 0, "old", 3, false) == FS_OK);
    assert(ourfs_v7_reflink(&v, &work, "/live/seed", "/clone") == FS_OK);
    assert(ourfs_v7_snapshot(&v, &work, "/live", "/snapshot") == FS_OK);
    unsigned orphan;
    unsigned char block[4096], large[4 * 4096];
    memset(block, 42, sizeof(block));
    memset(large, 43, sizeof(large));
    assert(ourfs_v7_replace(&v, &work, "/gone", sizeof(large), 0, large, sizeof(large), false) == FS_OK);
    assert(ourfs_v7_file_id(&v, "/gone", &orphan) == FS_OK);
    assert(ourfs_v7_unlink_open(&v, &work, "/gone", false, true) == FS_OK);
    assert(ourfs_v7_replace(&v, &work, "/fill", 0, 0, NULL, 0, false) == FS_OK);
    uint64_t offset = 0;
    enum fs_result r;
    do {
        r = ourfs_v7_replace(&v, &work, "/fill", offset + sizeof(block), offset, block, sizeof(block), true);
        if (r == FS_OK) { offset += sizeof(block); }
    } while (r == FS_OK && offset < v.blocks * sizeof(block));
    assert(offset && r == FS_NO_SPACE);
    assert(ourfs_v7_replace(&v, &work, "/clone", sizeof(large), 0, large, sizeof(large), true) == FS_NO_SPACE);
    for (unsigned i = 0; i < OURFS_V7_INODES; ++i) {
        char name[40];
        snprintf(name, sizeof(name), "/empty-%u", i);
        r = ourfs_v7_replace(&v, &work, name, 0, 0, NULL, 0, false);
        if (r != FS_OK) { break; }
    }
    assert(r == FS_NO_SPACE || r == FS_NO_NODES);
    unsigned before = m.steps;
    r = ourfs_v7_snapshot(&v, &work, "/live", "/overflow");
    assert(m.steps == before);
    assert(r == FS_NO_SPACE || r == FS_NO_NODES);
    bool directory;
    uint64_t length;
    assert(ourfs_v7_stat(&v, "/overflow", &directory, &length) == FS_NOT_FOUND);
    size_t count;
    assert(
        ourfs_v7_read(&v, "/snapshot/seed", 0, block, sizeof(block), &count) == FS_OK && count == 3 &&
        !memcmp(block, "old", 3));
    assert(
        ourfs_v7_read(&v, "/clone", 0, block, sizeof(block), &count) == FS_OK && count == 3 &&
        !memcmp(block, "old", 3));
    validate(&v);
    reopen(&m, &d, &v);
    assert(ourfs_v7_reap_all(&v, &work) == FS_OK);
    assert(ourfs_v7_snapshot_remove(&v, &work, "/snapshot") == FS_OK);
    memset(block, 67, sizeof(block));
    assert(ourfs_v7_replace(&v, &work, "/fill", offset + sizeof(block), offset, block, sizeof(block), true) == FS_OK);
    validate(&v);
    free(m.bytes);
    puts("PASS: near-full append, reflink and snapshot preserve prior data and reclamation permits reuse.");
}

static enum block_result discard_sectors(void *context, uint64_t lba, unsigned sectors)
{
    struct media *m = context;
    assert(sectors && sectors <= 128 * 8 && lba + sectors <= m->size / SECTOR);
    if (step(m) != BLOCK_OK) { return BLOCK_IO; }
    memset(m->bytes + lba * SECTOR, 0, sectors * SECTOR);
    return BLOCK_OK;
}

static void compressed_trim(void)
{
    struct media m;
    struct block_device d;
    struct ourfs_v7_volume v;
    prepare(&m, &d, &v, SMALL_BYTES, OURFS_V7_CHECKED | OURFS_V7_PATH_COW | OURFS_V7_LARGE_INDEX | OURFS_V7_COMPRESSED);
    unsigned char data[4096], out[4096];
    size_t count;
    memset(data, 'A', sizeof(data));
    assert(ourfs_v7_mkdir(&v, &work, "/live") == FS_OK);
    assert(ourfs_v7_replace(&v, &work, "/live/file", sizeof(data), 0, data, sizeof(data), false) == FS_OK);
    size_t packed = 0;
    for (size_t i = 0; i < m.size; i += 4096) {
        if (!memcmp(m.bytes + i, "OURLZ4\x01", 7)) {
            packed = i;
            break;
        }
    }
    assert(packed);
    uint64_t payload_bytes = 0;
    for (unsigned i = 0; i < 8; ++i) { payload_bytes |= (uint64_t)m.bytes[packed + 8 + i] << (8 * i); }
    assert(payload_bytes && payload_bytes + 16 <= sizeof(data) / 2);
    bool enabled = true;
    assert(ourfs_v7_compression(&v, NULL, "/live/file", &enabled, false) == FS_OK && enabled);
    enabled = false;
    assert(ourfs_v7_compression(&v, &work, "/live", &enabled, true) == FS_OK);
    assert(ourfs_v7_compression(&v, &work, "/", &enabled, true) == FS_UNSUPPORTED);
    assert(ourfs_v7_mkdir(&v, &work, "/live/raw") == FS_OK);
    assert(ourfs_v7_compression(&v, NULL, "/live/raw", &enabled, false) == FS_OK && !enabled);
    memset(out, 'R', sizeof(out));
    assert(ourfs_v7_replace(&v, &work, "/live/raw/plain", sizeof(out), 0, out, sizeof(out), false) == FS_OK);
    assert(ourfs_v7_compression(&v, NULL, "/live/raw/plain", &enabled, false) == FS_OK && !enabled);
    bool raw_found = false;
    for (size_t i = 0; i < m.size; i += sizeof(out)) {
        if (!memcmp(m.bytes + i, out, sizeof(out))) {
            raw_found = true;
            break;
        }
    }
    assert(raw_found);
    enabled = true;
    assert(ourfs_v7_compression(&v, &work, "/live/raw/plain", &enabled, true) == FS_OK);
    /* A partial rewrite can switch one block to compressed storage. The
     * unchanged name policy and the block encoding both survive remount. */
    unsigned raw_id;
    assert(ourfs_v7_file_id(&v, "/live/raw/plain", &raw_id) == FS_OK);
    assert(ourfs_v7_patch_inode(&v, &work, raw_id, sizeof(out), 51, "Q", 1) == FS_OK);
    for (unsigned i = 0; i < 4096; i += 127) {
        unsigned char value;
        assert(ourfs_v7_read(&v, "/live/raw/plain", i, &value, 1, &count) == FS_OK && count == 1 && value == 'R');
    }
    reopen(&m, &d, &v);
    assert(ourfs_v7_compression(&v, NULL, "/live/raw/plain", &enabled, false) == FS_OK && enabled);
    assert(ourfs_v7_read(&v, "/live/raw/plain", 51, out, 1, &count) == FS_OK && count == 1 && out[0] == 'Q');
    validate(&v);
    assert(ourfs_v7_snapshot(&v, &work, "/live", "/retained") == FS_OK);
    assert(ourfs_v7_reflink(&v, &work, "/live/file", "/clone") == FS_OK);
    unsigned id;
    assert(ourfs_v7_file_id(&v, "/live/file", &id) == FS_OK);
    assert(ourfs_v7_patch_inode(&v, &work, id, sizeof(data), 123, "B", 1) == FS_OK);
    assert(
        ourfs_v7_read(&v, "/live/file", 0, out, sizeof(out), &count) == FS_OK && count == sizeof(out) &&
        out[123] == 'B' && out[122] == 'A');
    assert(ourfs_v7_unlink(&v, &work, "/live/file", false) == FS_OK);
    validate(&v);
    uint64_t cursor = 0, discarded = 0;
    assert(ourfs_v7_trim(&v, &cursor, 4096, &discarded) == FS_UNSUPPORTED);
    d.discard = discard_sectors;
    m.cut = m.steps + 4; /* Interrupt after the first discard completes. */
    assert(ourfs_v7_trim(&v, &cursor, 4096, &discarded) == FS_IO && discarded && cursor == 0);
    reopen(&m, &d, &v);
    validate(&v);
    struct block_cache_stats before = block_cache_stats();
    assert(ourfs_v7_trim(&v, &cursor, 4096, &discarded) == FS_OK && discarded && cursor == v.blocks);
    struct block_cache_stats after = block_cache_stats();
    assert(after.discard_requests > before.discard_requests);
    assert(after.discard_sectors - before.discard_sectors == discarded * OURFS_V7_BLOCK_SECTORS);
    assert(after.discard_errors == before.discard_errors);
    reopen(&m, &d, &v);
    assert(
        ourfs_v7_read(&v, "/retained/file", 0, out, sizeof(out), &count) == FS_OK && count == sizeof(out) &&
        !memcmp(data, out, sizeof(data)));
    assert(ourfs_v7_read(&v, "/clone", 0, out, sizeof(out), &count) == FS_OK && !memcmp(data, out, sizeof(data)));
    m.bytes[packed + 8] ^= 0xff;
    assert(ourfs_v7_read(&v, "/clone", 0, out, sizeof(out), &count) == FS_CORRUPT);
    m.bytes[packed + 8] ^= 0xff;
    validate(&v);
    free(m.bytes);
    puts(
        "PASS: compression policy inheritance, random reads, at least 2:1 encoded bytes, snapshot, reflink, discard, "
        "reopen and malformed payload rejection.");
}

int main(void)
{
    dense_leaves_stay_contiguous();
    wide_file_recovery();
    sparse_growth_uses_current_quota_state();
    fourth_inode_group();
    streamed_publication_recovery();
    compressed_trim();
    scrub();
    near_full();
    orphan_recovery();
    large_index();
    snapshot_remove();
    streamed_file();
    return 0;
}
