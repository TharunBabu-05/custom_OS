#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <assert.h>
#include "elf_app.h"
#include "dns.h"
#include "firewall.h"
#include "ssh2.h"
#include "tls13_client.h"
#if FUZZ_KIND == 5
#include "xhci_test.h"
#elif FUZZ_KIND == 6
#include "http1.h"
#elif FUZZ_KIND == 7
#include "dhcp.h"
#elif FUZZ_KIND == 8
#include "tcp.h"
#include "net_wire.h"
#elif FUZZ_KIND == 9 || FUZZ_KIND == 10
#include "block.h"
#include "fat32.h"
#include "ourfs_v7.h"
#include <stdlib.h>
#elif FUZZ_KIND == 12
#include "../user/runtime/posix/regex.h"
#include <stdlib.h>
#elif FUZZ_KIND == 13
#include "../user/runtime/sed_engine.h"
#include <stdlib.h>
#elif FUZZ_KIND == 14
#include "../user/runtime/shutil.h"
#elif FUZZ_KIND == 15
#include "../user/runtime/encode.h"
#elif FUZZ_KIND == 16
#include "../user/runtime/filesplit.h"
#elif FUZZ_KIND == 17
#include "../user/runtime/filetype.h"
#elif FUZZ_KIND == 18
#include "../user/runtime/charconv.h"
#elif FUZZ_KIND == 19
#include "../user/runtime/dc_engine.h"
#elif FUZZ_KIND == 20
#include "../user/runtime/life.h"
#elif FUZZ_KIND == 21
#include "../user/runtime/markdown.h"
#elif FUZZ_KIND == 22
#include "image_pnm.h"
#elif FUZZ_KIND == 23
#include "json_patch.h"
#elif FUZZ_KIND == 24
#include "../user/runtime/xxd_engine.h"
#elif FUZZ_KIND == 25
#include "../user/runtime/tabulate.h"
#elif FUZZ_KIND == 26
#include "../user/runtime/look.h"
#elif FUZZ_KIND == 27
#include "shamir.h"
#elif FUZZ_KIND == 28
#include "bech32.h"
#elif FUZZ_KIND == 29
#include "../user/runtime/qprint.h"
#elif FUZZ_KIND == 30
#include "../user/runtime/uucode.h"
#elif FUZZ_KIND == 31
#include "../user/runtime/hexrec.h"
#elif FUZZ_KIND == 32
#include "crc_model.h"
#elif FUZZ_KIND == 33
#include "x509_info.h"
#elif FUZZ_KIND == 34
#include "../user/runtime/sudoku.h"
#elif FUZZ_KIND == 35
#include "../user/runtime/graph.h"
#elif FUZZ_KIND == 36
#include "../user/runtime/huffman.h"
#elif FUZZ_KIND == 37
#include "../user/runtime/rgrep_engine.h"
#elif FUZZ_KIND == 38
#include "json_format.h"
#elif FUZZ_KIND == 39
#include "units.h"
#elif FUZZ_KIND == 40
#include "numfmt.h"
#elif FUZZ_KIND == 41
#include "../user/runtime/sortkey.h"
#elif FUZZ_KIND == 42
#include "ustats.h"
#elif FUZZ_KIND == 43
#include "../user/runtime/ctags.h"
#elif FUZZ_KIND == 44
#include "../user/runtime/sloc.h"
#elif FUZZ_KIND == 45
#include "../user/runtime/utest.h"
#elif FUZZ_KIND == 46
#include "../user/runtime/maze.h"
#elif FUZZ_KIND == 47
#include "../user/runtime/cdecl.h"
#endif

int LLVMFuzzerTestOneInput(const uint8_t *, size_t);

#if FUZZ_KIND == 47
struct fuzz_cdecl_text {
    char data[8192];
    size_t used;
};
static bool fuzz_cdecl_collect(void *context, const char *data, size_t bytes)
{
    struct fuzz_cdecl_text *t = context;
    if (bytes > sizeof(t->data) - t->used) { return false; }
    memcpy(t->data + t->used, data, bytes);
    t->used += bytes;
    return true;
}
#endif

#if FUZZ_KIND == 46
struct fuzz_maze_text {
    char data[(2 * MZ_MAX + 2) * (2 * MZ_MAX + 1)];
    size_t used;
};
static bool fuzz_maze_collect(void *context, const char *data, size_t bytes)
{
    struct fuzz_maze_text *t = context;
    if (bytes > sizeof(t->data) - t->used) { return false; }
    memcpy(t->data + t->used, data, bytes);
    t->used += bytes;
    return true;
}
#endif

#if FUZZ_KIND == 45
static bool fuzz_utest_read(struct ut_tap *tap, const uint8_t *data, size_t size, size_t piece)
{
    ut_tap_begin(tap);
    for (size_t at = 0; at < size; at += piece) {
        ut_tap_feed(tap, (const char *)data + at, size - at < piece ? size - at : piece);
    }
    return ut_tap_end(tap);
}
#endif

#if FUZZ_KIND == 44
static struct sl_counts fuzz_uloc_count(enum sl_language language, const uint8_t *data, size_t size, size_t piece)
{
    static struct sl_file file;
    struct sl_counts counts = {0};
    sl_begin(&file, language);
    for (size_t at = 0; at < size; at += piece) {
        sl_feed(&file, (const char *)data + at, size - at < piece ? size - at : piece);
    }
    sl_end(&file, &counts);
    return counts;
}
#endif

#if FUZZ_KIND == 43
static bool fuzz_utags_count(void *context, const char *data, size_t bytes)
{
    size_t *written = context;
    (void)data;
    *written += bytes;
    return true;
}
#endif

#if FUZZ_KIND == 42
static bool fuzz_ustats_count(void *context, const char *data, size_t bytes)
{
    size_t *written = context;
    (void)data;
    *written += bytes;
    return true;
}
#endif

#if FUZZ_KIND == 41
struct fuzz_sort {
    const char *text[64];
    size_t bytes[64];
    const struct sk_order *order;
};
static int fuzz_sort_compare(void *context, uint32_t a, uint32_t b)
{
    const struct fuzz_sort *s = context;
    return sk_compare(s->order, s->text[a], s->bytes[a], s->text[b], s->bytes[b]);
}
#endif

#if FUZZ_KIND == 40
static bool fuzz_numfmt_count(void *context, const char *data, size_t bytes)
{
    size_t *written = context;
    (void)data;
    *written += bytes;
    return true;
}
#endif

#if FUZZ_KIND == 39
static bool fuzz_units_count(void *context, const char *data, size_t bytes)
{
    size_t *written = context;
    (void)data;
    *written += bytes;
    return true;
}
#endif

#if FUZZ_KIND == 38
struct fuzz_jfmt {
    char data[6 * 16384 + 64]; /* \u escapes make text at most six times longer */
    size_t used;
    bool full;
};
static bool fuzz_jfmt_collect(void *context, const char *data, size_t bytes)
{
    struct fuzz_jfmt *s = context;
    if (bytes > sizeof(s->data) - s->used) {
        s->full = true;
        return true;
    }
    memcpy(s->data + s->used, data, bytes);
    s->used += bytes;
    return true;
}
#endif

#if FUZZ_KIND == 37
static bool fuzz_rgrep_count(void *context, const char *data, size_t bytes)
{
    size_t *written = context;
    (void)data;
    *written += bytes;
    return true;
}
#endif

#if FUZZ_KIND == 36
struct fuzz_huff {
    unsigned char data[1 << 21];
    size_t used;
};
static bool fuzz_huff_collect(void *context, const void *data, size_t bytes)
{
    struct fuzz_huff *s = context;
    if (bytes > sizeof(s->data) - s->used) { return false; }
    memcpy(s->data + s->used, data, bytes);
    s->used += bytes;
    return true;
}
#endif

#if FUZZ_KIND == 33
static bool fuzz_x509_info_count(void *context, const char *data, size_t bytes)
{
    size_t *written = context;
    (void)data;
    *written += bytes;
    return true;
}
#endif

#if FUZZ_KIND == 31
struct fuzz_hr {
    char data[1 << 20];
    size_t used;
};
static bool fuzz_hr_collect(void *context, const char *data, size_t bytes)
{
    struct fuzz_hr *s = context;
    assert(bytes <= sizeof(s->data) - s->used);
    memcpy(s->data + s->used, data, bytes);
    s->used += bytes;
    return true;
}
#endif

#if FUZZ_KIND == 30
struct fuzz_uu {
    char data[1 << 18];
    size_t used;
    unsigned files;
};
static bool fuzz_uu_collect(void *context, const char *data, size_t bytes)
{
    struct fuzz_uu *s = context;
    assert(bytes <= sizeof(s->data) - s->used);
    memcpy(s->data + s->used, data, bytes);
    s->used += bytes;
    return true;
}
static bool fuzz_uu_begin(void *context, const char *name, unsigned mode)
{
    struct fuzz_uu *s = context;
    assert(name[0] && strlen(name) <= UU_NAME_MAX && mode <= 0777777);
    ++s->files;
    return true;
}
#endif

#if FUZZ_KIND == 29
struct fuzz_qp {
    char data[1 << 17];
    size_t used;
};
static bool fuzz_qp_collect(void *context, const char *data, size_t bytes)
{
    struct fuzz_qp *s = context;
    assert(bytes <= sizeof(s->data) - s->used);
    memcpy(s->data + s->used, data, bytes);
    s->used += bytes;
    return true;
}
/* Encoded text is printable ASCII, tabs and line ends, in lines of at most
 * 78 characters (75 and a space that became "=20") before the line end. */
static void fuzz_qp_check_lines(const struct fuzz_qp *s)
{
    size_t column = 0;
    for (size_t i = 0; i < s->used; ++i) {
        unsigned char c = (unsigned char)s->data[i];
        assert(c == '\t' || c == '\r' || c == '\n' || (c >= 32 && c <= 126));
        column = c == '\n' ? 0 : column + 1;
        assert(column <= 79);
    }
}
#endif

#if FUZZ_KIND == 28
static bool fuzz_bech32_lower_equal(const char *text, const uint8_t *data, size_t size)
{
    for (size_t i = 0; i < size; ++i) {
        uint8_t c = data[i] >= 'A' && data[i] <= 'Z' ? (uint8_t)(data[i] + 32) : data[i];
        if ((uint8_t)text[i] != c) { return false; }
    }
    return !text[size];
}
#endif

#if FUZZ_KIND == 25
static bool fuzz_tabulate_count(void *context, const char *data, size_t bytes)
{
    size_t *written = context;
    (void)data;
    *written += bytes;
    return true;
}
struct fuzz_tsort {
    const struct tb_graph *graph;
    unsigned lines, position[TB_NODES];
};
/* Records the output line of each node: names are written straight from the graph's buffer. */
static bool fuzz_tsort_out(void *context, const char *data, size_t bytes)
{
    struct fuzz_tsort *s = context;
    if (bytes == 1 && data[0] == '\n') {
        ++s->lines;
    } else if (bytes) {
        for (unsigned id = 0; id < s->graph->nodes; ++id) {
            if (data == s->graph->names + s->graph->name_start[id]) { s->position[id] = s->lines; }
        }
    }
    return true;
}
static bool fuzz_tsort_ignore(void *context, const char *data, size_t bytes)
{
    (void)context, (void)data, (void)bytes;
    return true;
}
static bool fuzz_blank(uint8_t c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }
#endif

#if FUZZ_KIND == 26
struct fuzz_look {
    const uint8_t *data;
    size_t size, written;
};
static long fuzz_look_read(void *context, uint64_t offset, char *data, size_t bytes)
{
    const struct fuzz_look *f = context;
    if (offset >= f->size) { return 0; }
    if (bytes > f->size - offset) { bytes = f->size - (size_t)offset; }
    memcpy(data, f->data + offset, bytes);
    return (long)bytes;
}
static bool fuzz_look_write(void *context, const char *data, size_t bytes)
{
    struct fuzz_look *f = context;
    (void)data;
    f->written += bytes;
    return true;
}
#endif

#if FUZZ_KIND == 24
struct fuzz_xxd {
    char data[1 << 20];
    size_t used;
};
static bool fuzz_xxd_collect(void *context, const void *data, size_t bytes)
{
    struct fuzz_xxd *s = context;
    if (bytes > sizeof(s->data) - s->used) {
        s->used = sizeof(s->data);
        return true;
    }
    memcpy(s->data + s->used, data, bytes);
    s->used += bytes;
    return true;
}
#endif

#if FUZZ_KIND == 21
static bool fuzz_markdown_count(void *context, const char *data, size_t bytes)
{
    size_t *written = context;
    (void)data;
    *written += bytes;
    return true;
}
#endif

#if FUZZ_KIND == 19
static bool fuzz_dc_count(void *context, const char *data, size_t bytes)
{
    size_t *written = context;
    (void)data;
    *written += bytes;
    return true;
}
#endif

#if FUZZ_KIND == 18
static bool fuzz_iconv_count(void *context, const void *data, size_t bytes)
{
    size_t *written = context;
    (void)data;
    *written += bytes;
    return true;
}
#endif

#if FUZZ_KIND == 17
static bool fuzz_strings_count(void *context, const char *data, size_t bytes)
{
    size_t *written = context;
    (void)data;
    *written += bytes;
    return true;
}
#endif

#if FUZZ_KIND == 16
struct fuzz_split {
    const char *in;
    unsigned pieces;
};
static int fuzz_split_line(void *context, char *line, size_t *bytes, bool *newline)
{
    struct fuzz_split *s = context;
    if (!*s->in) { return 0; }
    const char *end = strchr(s->in, '\n');
    *bytes = (size_t)(end - s->in);
    memcpy(line, s->in, *bytes);
    *newline = true;
    s->in = end + 1;
    return 1;
}
static long fuzz_split_bytes(void *context, char *data, size_t capacity)
{
    (void)context;
    (void)data;
    (void)capacity;
    return 0;
}
static bool fuzz_split_open(void *context, unsigned index)
{
    struct fuzz_split *s = context;
    s->pieces = index + 1;
    return true;
}
static bool fuzz_split_write(void *context, const char *data, size_t bytes)
{
    (void)context;
    (void)data;
    (void)bytes;
    return true;
}
#endif

#if FUZZ_KIND == 15
static bool fuzz_encode_count(void *context, const char *data, size_t bytes)
{
    size_t *written = context;
    (void)data;
    *written += bytes;
    return true;
}
#endif

#if FUZZ_KIND == 14
/* Output sink: stops once a megabyte has been written (seq may be long). */
static bool fuzz_count(void *context, const char *data, size_t bytes)
{
    size_t *written = context;
    (void)data;
    *written += bytes;
    return *written < (1u << 20);
}
#endif

#if FUZZ_KIND == 13
struct fuzz_sed_input {
    unsigned line;
    size_t written;
};
static int fuzz_sed_read(void *context, char *line, size_t *bytes)
{
    static const char *const lines[] = {"alpha beta", "", "gamma\tdelta 42"};
    struct fuzz_sed_input *in = context;
    if (in->line == 3) { return 0; }
    const char *text = lines[in->line++];
    *bytes = strlen(text);
    memcpy(line, text, *bytes);
    return 1;
}
static bool fuzz_sed_write(void *context, const char *data, size_t bytes)
{
    struct fuzz_sed_input *in = context;
    (void)data;
    in->written += bytes;
    return in->written < (1u << 22);
}
#endif

#if FUZZ_KIND == 7 || FUZZ_KIND == 8
/* The input is a list of frames, each prefixed by a big-endian 16-bit length,
 * so one input can drive a protocol through several states. */
static bool next_frame(const uint8_t **data, size_t *size, uint8_t *frame, size_t capacity, size_t *bytes)
{
    if (*size < 2) { return false; }
    size_t n = (size_t)(*data)[0] << 8 | (*data)[1];
    *data += 2;
    *size -= 2;
    if (n > *size) { n = *size; }
    if (n > capacity) { n = capacity; }
    memcpy(frame, *data, n);
    *data += n;
    *size -= n;
    *bytes = n;
    return true;
}
/* Rewrite the IPv4 header checksum so mutations reach the transport parser. */
static void fix_ipv4(uint8_t *frame, size_t bytes)
{
    if (bytes < 34 || frame[12] != 8 || frame[13] != 0 || (frame[14] >> 4) != 4) { return; }
    uint8_t *v = frame + 14;
    v[10] = v[11] = 0;
    uint32_t sum = 0;
    for (unsigned i = 0; i < 20; i += 2) { sum += (uint32_t)v[i] << 8 | v[i + 1]; }
    while (sum >> 16) { sum = (sum & 0xffff) + (sum >> 16); }
    v[10] = (uint8_t)(~sum >> 8);
    v[11] = (uint8_t)~sum;
}
#endif

#if FUZZ_KIND == 9 || FUZZ_KIND == 10
/* A valid volume is built once. Each input is XORed onto the volume's
 * metadata sectors in order, 512 bytes per sector, so an all-zero input is
 * the clean volume and mutations corrupt the structures the mount, lookup,
 * read and check paths parse. */
enum { SECTOR = 512, FAT_SECTORS = 70000, V7_SECTORS = 4096, TARGETS = 8 };
static unsigned char *media;
static uint64_t media_sectors;
static uint64_t targets[TARGETS];
static unsigned target_count;
static enum block_result media_read(void *context, uint64_t lba, unsigned char *sector)
{
    (void)context;
    if (lba >= media_sectors) { return BLOCK_RANGE; }
    memcpy(sector, media + lba * SECTOR, SECTOR);
    return BLOCK_OK;
}
static enum block_result media_write(void *context, uint64_t lba, const unsigned char *sector)
{
    (void)context;
    if (lba >= media_sectors) { return BLOCK_RANGE; }
    memcpy(media + lba * SECTOR, sector, SECTOR);
    return BLOCK_OK;
}
static enum block_result media_flush(void *context)
{
    (void)context;
    return BLOCK_OK;
}
static struct block_device writable_media(uint64_t count)
{
    media_sectors = count;
    media = calloc((size_t)count, SECTOR);
    assert(media);
    return (struct block_device){
        .sectors = count, .capacity_known = true, .read = media_read, .write = media_write, .flush = media_flush};
}
static unsigned char saved[TARGETS][SECTOR];
static void apply(const uint8_t *data, size_t size)
{
    for (unsigned t = 0; t < target_count; ++t) {
        unsigned char *sector = media + targets[t] * SECTOR;
        memcpy(saved[t], sector, SECTOR);
        for (size_t i = 0; i < SECTOR && t * SECTOR + i < size; ++i) { sector[i] ^= data[t * SECTOR + i]; }
    }
}
#if FUZZ_KIND == 9
/* The FAT32 mount is read-only, so restoring the patched sectors is enough.
 * OurFS v7 may replay its journal and restores the whole volume instead. */
static void restore(void)
{
    for (unsigned t = 0; t < target_count; ++t) { memcpy(media + targets[t] * SECTOR, saved[t], SECTOR); }
}
#endif
uint64_t timer_ticks(void);
uint64_t timer_frequency(void);
void fs_get_identity(unsigned *uid, unsigned *gid);
uint64_t timer_ticks(void) { return 0; }
uint64_t timer_frequency(void) { return 1000; }
void fs_get_identity(unsigned *uid, unsigned *gid) { *uid = *gid = 0; }
#endif

#if FUZZ_KIND == 6
struct http_input {
    const uint8_t *data;
    size_t size;
};
static int64_t http_read(void *context, void *out, size_t capacity)
{
    struct http_input *in = context;
    /* Short reads split headers across buffer refills. */
    size_t n = in->size < capacity ? in->size : capacity;
    if (n > 61) { n = 61; }
    memcpy(out, in->data, n);
    in->data += n;
    in->size -= n;
    return (int64_t)n;
}
static bool http_write(void *context, const void *data, size_t size)
{
    (void)context;
    (void)data;
    (void)size;
    return true;
}
static bool http_sink(void *context, const void *data, size_t size)
{
    (void)data;
    *(size_t *)context += size;
    return true;
}
#elif FUZZ_KIND == 8
/* The next sequence number the stack will send. An input ACK number of 1 is
 * a placeholder for it, so inputs can complete the handshake even though the
 * stack's ISN is unpredictable; any other value is used as given. */
static uint32_t tcp_next;
static enum block_result tcp_discard(void *context, const struct tcp_packet *packet)
{
    (void)context;
    uint32_t advance = (uint32_t)packet->bytes + ((packet->flags & 0x02) != 0) + ((packet->flags & 0x01) != 0);
    tcp_next = packet->seq + advance;
    return BLOCK_OK;
}
#elif FUZZ_KIND == 9
static bool fat_entry(const struct fat32_entry *entry, void *context)
{
    assert(strlen(entry->name) <= FAT32_NAME_MAX);
    ++*(unsigned *)context;
    return true;
}
#elif FUZZ_KIND == 10
static void v7_entry(const char *name, bool directory, size_t bytes, void *context)
{
    (void)directory;
    (void)bytes;
    assert(name);
    ++*(unsigned *)context;
}
#endif

#if FUZZ_KIND == 1 || FUZZ_KIND == 2
struct input {
    const uint8_t *data;
    size_t size;
};
static bool read_bytes(void *context, void *out, size_t size)
{
    struct input *in = context;
    if (size > in->size) { return false; }
    if (size) {
        memcpy(out, in->data, size);
        in->data += size;
        in->size -= size;
    }
    return true;
}
static bool discard(void *context, const void *data, size_t size)
{
    (void)context;
    (void)data;
    (void)size;
    return true;
}
static bool no_entropy(void *context, void *data, size_t size)
{
    (void)context;
    (void)data;
    (void)size;
    return false;
}
#endif

#if FUZZ_KIND == 0
static bool resolve(void *context, const char *name, uint64_t *value)
{
    (void)context;
    (void)name;
    *value = APP_LARGE_BASE;
    return true;
}
static bool store(void *context, uint64_t address, uint64_t value)
{
    (void)value;
    assert(app_elf_writable(context, address, 8));
    return true;
}
#elif FUZZ_KIND == 1
static bool no_signature(void *context, const unsigned char digest[32], unsigned char out[72], size_t *bytes)
{
    (void)context;
    (void)digest;
    (void)out;
    (void)bytes;
    return false;
}
static bool reject_cert(const struct pinned_cert *cert, void *context)
{
    (void)cert;
    (void)context;
    return false;
}
#endif

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
#if FUZZ_KIND == 0
    struct app_image_plan plan = {0};
    if (app_elf_plan(data, size, &plan) == APP_ELF_OK) {
        assert(plan.count && plan.count <= APP_ELF_MAX_SEGMENTS);
        for (unsigned i = 0; i < plan.count; ++i) {
            const struct app_segment *segment = &plan.segments[i];
            assert(segment->offset <= size && segment->filesz <= size - segment->offset);
            assert((segment->flags & (APP_PF_W | APP_PF_X)) != (APP_PF_W | APP_PF_X));
        }
        struct app_elf_dynamic dynamic;
        if (app_elf_dynamic(data, &plan, &dynamic)) {
            (void)app_elf_relocate(data, &plan, &dynamic, resolve, store, &plan);
        }
    }
#elif FUZZ_KIND == 1
    struct input in = {data, size};
    const struct tls13_io io = {&in, read_bytes, discard, no_entropy};
    struct tls13_channel channel = {0};
    const struct tls13_certificate certificate = {data, size};
    const struct tls13_identity identity = {.chain = &certificate, .count = 1, .sign = no_signature};
    (void)tls13_accept(&channel, &io, &identity);
    struct tls13_server_params params;
    unsigned char secret[32] = {0};
    (void)tls13_server_parameters(data, size, &params);
    (void)tls13_authenticate(data, size, secret, "fixture.test", reject_cert, NULL);
#elif FUZZ_KIND == 2
    struct input in = {data, size};
    struct ssh_peer peer = {.io = {&in, read_bytes, discard, no_entropy}};
    struct ssh_fields fields;
    if (ssh_receive_step(&peer, &fields) == SSH_RECEIVE_MESSAGE) {
        (void)ssh_byte(&fields);
        (void)ssh_uint(&fields);
        (void)ssh_string(&fields);
    }
    (void)ssh_known_hosts(data, size, NULL, 0, NULL);
#elif FUZZ_KIND == 3
    struct dns_query query = {0};
    const unsigned char entropy[32] = {0x31, 0x13};
    assert(dns_begin(&query, "fixture.test", entropy) == BLOCK_OK);
    query.issued = query.written = true;
    (void)dns_receive_tcp(&query, data, size);
#elif FUZZ_KIND == 4
    firewall_clear();
    firewall_profile(true);
    (void)firewall_frame(UOS_FW_IN, data, size, 1);
    const uint8_t *frame = data;
    size_t bytes = size;
    (void)firewall_ingress(1, &frame, &bytes, 2);
#elif FUZZ_KIND == 5
    struct usb_device_info info = {0};
    (void)usb_parse_device(data, size, &info);
    info = (struct usb_device_info){0};
    (void)usb_parse_configuration(data, size, &info);
    struct usb2_hub hub;
    memset(&hub, 0, sizeof(hub));
    (void)usb_parse_hub(data, size, &hub);
    struct usb_mouse_layout mouse;
    memset(&mouse, 0, sizeof(mouse));
    (void)usb_parse_mouse_report(data, size, &mouse);
    struct usb_keyboard_layout keyboard;
    memset(&keyboard, 0, sizeof(keyboard));
    (void)usb_parse_keyboard_report(data, size, &keyboard);
#elif FUZZ_KIND == 6
    for (unsigned request = 0; request < 2; ++request) {
        struct http_input in = {data, size};
        struct http1_io io = {.context = &in, .read = http_read, .write = http_write};
        struct http1_message message;
        memset(&message, 0, sizeof(message));
        if (http1_headers(&io, &message, request) == 1) {
            assert(
                memchr(message.path, 0, sizeof(message.path)) && memchr(message.location, 0, sizeof(message.location)));
            char host[254], target[HTTP1_PATH_MAX];
            unsigned port;
            (void)http1_redirect(&message, "fixture.test", 443, host, &port, target);
            size_t received = 0;
            if (http1_body(&io, &message, http_sink, &received) && message.has_length && !message.chunked) {
                assert(received == message.length);
            }
        }
    }
#elif FUZZ_KIND == 7
    static const unsigned char mac[6] = {2, 0, 0, 0, 0, 0x10};
    static const unsigned char entropy[10] = {0x12, 0x34, 0x56, 0x78, 1, 2, 3, 4, 5, 6};
    struct dhcp_client client;
    assert(dhcp_client_init(&client, mac, entropy) == BLOCK_OK);
    uint8_t frame[1514];
    size_t bytes;
    while (next_frame(&data, &size, frame, sizeof(frame), &bytes)) {
        /* Address the frame and transaction to this client, so mutations
         * reach the options parser instead of the identity checks. */
        if (bytes >= 6) { memcpy(frame, mac, 6); }
        if (bytes >= 42 + 34) {
            uint8_t *b = frame + 42;
            b[4] = (uint8_t)(client.xid >> 24);
            b[5] = (uint8_t)(client.xid >> 16);
            b[6] = (uint8_t)(client.xid >> 8);
            b[7] = (uint8_t)client.xid;
            memcpy(b + 28, mac, 6);
            frame[40] = frame[41] = 0; /* No UDP checksum. */
        }
        fix_ipv4(frame, bytes);
        dhcp_receive(&client, frame, bytes);
    }
#elif FUZZ_KIND == 8
    static const unsigned char mac[6] = {2, 0, 0, 0, 0, 1}, ip[4] = {192, 0, 2, 1}, mask[4] = {255, 255, 255, 0},
                               secret[32] = {7};
    assert(tcp_link_up(mac, ip, mask, secret));
    assert(tcp_listen(1, 80) > 0);
    uint8_t frame[TCP_FRAME_MAX];
    size_t bytes;
    uint64_t now = 1;
    while (next_frame(&data, &size, frame, sizeof(frame), &bytes)) {
        if (bytes >= 6) { memcpy(frame, mac, 6); }
        fix_ipv4(frame, bytes);
        if (bytes >= 54 && frame[12] == 8 && frame[13] == 0 && frame[23] == 6 && (frame[14] & 15) == 5) {
            size_t total = (size_t)frame[16] << 8 | frame[17];
            if (total >= 40 && total <= bytes - 14) {
                uint8_t *v = frame + 14, *u = v + 20;
                if (net_be32(u + 8) == 1) {
                    u[8] = (uint8_t)(tcp_next >> 24);
                    u[9] = (uint8_t)(tcp_next >> 16);
                    u[10] = (uint8_t)(tcp_next >> 8);
                    u[11] = (uint8_t)tcp_next;
                }
                u[16] = u[17] = 0;
                unsigned sum = net_transport_checksum(v, u, total - 20, 6);
                u[16] = (uint8_t)(sum >> 8);
                u[17] = (uint8_t)sum;
            }
        }
        tcp_receive(frame, bytes);
        (void)tcp_service(tcp_discard, NULL, now++);
    }
    tcp_close_owner(1, now);
    tcp_link_down();
#elif FUZZ_KIND == 9
    static bool ready;
    if (!ready) {
        struct block_device disk = writable_media(FAT_SECTORS);
        unsigned char *mbr = media + 446;
        mbr[4] = 12;
        mbr[8] = 1;
        uint32_t length = FAT_SECTORS - 1;
        memcpy(mbr + 12, &length, 4);
        media[510] = 0x55;
        media[511] = 0xaa;
        assert(fat32_format(&disk, 1, length, "OUROSBOOT  ") == FS_OK);
        struct fat32_volume clean;
        assert(fat32_mount(&clean, &disk) == FS_OK && fat32_enable_writes(&clean) == FS_OK);
        assert(fat32_mkdir(&clean, "/tree") == FS_OK);
        assert(fat32_replace(&clean, "/tree/sample.bin", 3, 0, "yes", 3, false) == FS_OK);
        struct fat32_entry dir;
        assert(fat32_lookup(&clean, "/tree", &dir) == FS_OK);
        const uint64_t chosen[] = {
            0,
            1,
            clean.fsinfo,
            clean.fat_lba,
            clean.fat_lba + clean.fat_sectors,
            clean.data_lba,
            clean.data_lba + (uint64_t)(dir.cluster - 2) * clean.spc};
        for (unsigned i = 0; i < sizeof(chosen) / sizeof(chosen[0]); ++i) { targets[target_count++] = chosen[i]; }
        ready = true;
    }
    apply(data, size);
    /* Read-only, as the boot partition is mounted. */
    const struct block_device device = {.sectors = media_sectors, .capacity_known = true, .read = media_read};
    struct fat32_volume volume;
    if (fat32_mount(&volume, &device) == FS_OK) {
        unsigned entries = 0;
        (void)fat32_list(&volume, "/", fat_entry, &entries);
        (void)fat32_list(&volume, "/tree", fat_entry, &entries);
        struct fat32_entry file;
        if (fat32_lookup(&volume, "/tree/sample.bin", &file) == FS_OK && !file.directory) {
            unsigned char chunk[128];
            size_t count = 0;
            if (fat32_read(&volume, &file, 0, chunk, sizeof(chunk), &count) == FS_OK) {
                assert(count <= sizeof(chunk));
            }
        }
        size_t needed = fat32_check_workspace(&volume);
        void *check = needed && needed <= 64u << 20 ? malloc(needed) : NULL;
        if (check) {
            (void)fat32_check(&volume, check, needed, false);
            free(check);
        }
    }
    restore();
#elif FUZZ_KIND == 10
    static bool ready;
    static unsigned char *pristine;
    static struct block_device disk;
    if (!ready) {
        disk = writable_media(V7_SECTORS);
        assert(
            ourfs_v7_format(&disk, 0, V7_SECTORS, 32, OURFS_V7_CHECKED | OURFS_V7_PATH_COW | OURFS_V7_LARGE_INDEX) ==
            FS_OK);
        struct ourfs_v7_volume volume;
        assert(ourfs_v7_volume_open(&volume, &disk, 0) == FS_OK);
        static struct ourfs_v7_mutation work;
        static unsigned char file[9 * 4096];
        memset(file, 0xaa, sizeof(file));
        assert(ourfs_v7_mkdir(&volume, &work, "/tree") == FS_OK);
        assert(ourfs_v7_replace(&volume, &work, "/tree/file", sizeof(file), 0, file, sizeof(file), false) == FS_OK);
        uint64_t extent;
        memcpy(&extent, media + (volume.inodes + 2) * 4096 + 24, sizeof(extent));
        const uint64_t chosen[] = {
            0, 1, volume.inodes * 8, (volume.inodes + 1) * 8, (volume.inodes + 2) * 8, volume.bitmap * 8, extent * 8};
        for (unsigned i = 0; i < sizeof(chosen) / sizeof(chosen[0]); ++i) { targets[target_count++] = chosen[i]; }
        pristine = malloc(V7_SECTORS * SECTOR);
        assert(pristine);
        memcpy(pristine, media, V7_SECTORS * SECTOR);
        ready = true;
    }
    apply(data, size);
    /* Writable: opening a volume may replay its journal. */
    struct ourfs_v7_volume volume;
    if (ourfs_v7_volume_open(&volume, &disk, 0) == FS_OK) {
        size_t capacity = ourfs_v7_workspace(&volume);
        void *workspace = capacity && capacity <= 64u << 20 ? malloc(capacity) : NULL;
        if (workspace) {
            (void)ourfs_v7_validate(&volume, workspace, capacity);
            free(workspace);
        }
        unsigned entries = 0;
        (void)ourfs_v7_list(&volume, "/", v7_entry, &entries);
        (void)ourfs_v7_list(&volume, "/tree", v7_entry, &entries);
        unsigned char block[4096];
        size_t count = 0;
        if (ourfs_v7_read(&volume, "/tree/file", 4000, block, sizeof(block), &count) == FS_OK) {
            assert(count <= sizeof(block));
        }
    }
    memcpy(media, pristine, V7_SECTORS * SECTOR);
#elif FUZZ_KIND == 11
    /* 16-bit big-endian length-prefixed DER items: the anchor, a CRL, then
     * up to four chain certificates, leaf first (task 590). */
    struct tls13_certificate items[2 + TLS13_CERT_CHAIN_MAX];
    size_t count = 0;
    for (size_t at = 0; count < sizeof(items) / sizeof(*items) && size - at >= 2;) {
        size_t n = (size_t)data[at] << 8 | data[at + 1];
        at += 2;
        if (n > size - at) { break; }
        items[count++] = (struct tls13_certificate){data + at, n};
        at += n;
    }
    if (count >= 3) {
        const struct x509_trust trust = {
            .anchors = &items[0], .count = 1, .crls = &items[1], .crl_count = 1, .now = 1800000000};
        struct pinned_cert leaf;
        enum cert_result result = x509_verify_path(items + 2, count - 2, &trust, "fixture.test", X509_SERVER, &leaf);
        assert(result <= CERT_REVOKED);
        result = x509_verify_path(items + 2, count - 2, &trust, NULL, X509_CLIENT, &leaf);
        assert(result <= CERT_REVOKED);
    }
#elif FUZZ_KIND == 12
    /* Regular expressions (task 631): the first byte holds the compile flags
     * and the execution flags, the pattern runs to the first NUL and the rest
     * is the subject. Patterns and subjects are capped to keep runs short. */
    if (size >= 1 && size <= 2048) {
        char *copy = malloc(size);
        memcpy(copy, data + 1, size - 1);
        copy[size - 1] = 0;
        size_t pattern = strlen(copy);
        const char *text = copy + pattern + (pattern < size - 1);
        regex_t re;
        int cflags = data[0] & 15, eflags = data[0] >> 4 & 3;
        if (pattern <= 256 && !regcomp(&re, copy, cflags)) {
            regmatch_t m[10];
            int status = regexec(&re, text, 10, m, eflags);
            assert(status == 0 || status == REG_NOMATCH || status == REG_ESPACE);
            if (!status && !(cflags & REG_NOSUB)) {
                regoff_t length = (regoff_t)strlen(text);
                assert(m[0].rm_so >= 0 && m[0].rm_so <= m[0].rm_eo && m[0].rm_eo <= length);
                for (int i = 1; i < 10; ++i) {
                    assert(
                        (m[i].rm_so == -1 && m[i].rm_eo == -1) ||
                        (m[i].rm_so >= 0 && m[i].rm_so <= m[i].rm_eo && m[i].rm_eo <= length));
                }
            }
            regfree(&re);
        }
        free(copy);
    }
#elif FUZZ_KIND == 13
    /* sed scripts (task 622): the input is a script, run over three lines. */
    static struct sed editor;
    if (size <= 4096) {
        char script[4097];
        memcpy(script, data, size);
        script[size] = 0;
        if (sed_compile(&editor, script, size && data[0] & 1 ? SED_EXTENDED : 0)) {
            struct fuzz_sed_input input = {0};
            editor.step_limit = 100000;
            int status = sed_run(&editor, fuzz_sed_read, fuzz_sed_write, &input);
            assert(status >= 0 && status <= 2);
        }
        sed_free(&editor);
    }
#elif FUZZ_KIND == 14
    /* printf formats (task 624): NUL-separated format and up to seven arguments. */
    if (size <= 2048) {
        static char copy[2049];
        memcpy(copy, data, size);
        copy[size] = 0;
        const char *parts[8];
        unsigned count = 0;
        for (size_t at = 0; count < 8 && at <= size;) {
            parts[count++] = copy + at;
            at += strlen(copy + at) + 1;
        }
        size_t written = 0;
        int status = shutil_printf(parts[0], parts + 1, count - 1, fuzz_count, &written, fuzz_count);
        assert(status >= 0 && status <= 2);
        status = shutil_seq(
            parts[0], count > 2 ? parts[1] : NULL, parts[count > 1 ? count - 1 : 0], ",", size & 1, fuzz_count,
            &written);
        assert(status >= 0 && status <= 2);
    }
#elif FUZZ_KIND == 15
    /* base64 and base32 text, od lines and checksum lines (task 626). */
    size_t written = 0;
    for (int base32 = 0; base32 < 2; ++base32) {
        struct enc_codec codec;
        enc_init(&codec, base32, 0);
        assert(enc_decode(&codec, (const char *)data, size, fuzz_encode_count, &written));
        assert(written <= size);
        written = 0;
        (void)enc_decode_end(&codec);
    }
    static const char *const types[] = {"x1", "x2", "x4", "o2", "d4", "u2", "c"};
    for (size_t at = 0; at < size && at < 256; at += 16) {
        size_t n = size - at < 16 ? size - at : 16;
        assert(enc_od_line(types[(at / 16) % 7], "odxn"[(at / 16) % 4], at, data + at, n, fuzz_encode_count, &written));
    }
    char line[300];
    size_t n = size < sizeof(line) - 1 ? size : sizeof(line) - 1;
    memcpy(line, data, n);
    line[n] = 0;
    unsigned char digest[64];
    size_t digest_bytes;
    const char *name = enc_check_line(line, digest, &digest_bytes);
    assert(!name || (digest_bytes == 32 || digest_bytes == 64));
#elif FUZZ_KIND == 16
    /* csplit operands (task 662): NUL-separated operands, run over ten lines. */
    if (size <= 1024) {
        static char copy[1025];
        memcpy(copy, data, size);
        copy[size] = 0;
        const char *operands[8];
        unsigned count = 0;
        for (size_t at = 0; count < 8 && at < size;) {
            operands[count++] = copy + at;
            at += strlen(copy + at) + 1;
        }
        static struct fs_patterns patterns;
        if (fs_csplit_parse(&patterns, operands, count)) {
            struct fuzz_split input = {"1\n2\nalpha\n4\nbeta\n6\n7\ngamma\n9\n10\n", 0};
            struct fs_io io = {fuzz_split_line, fuzz_split_bytes, fuzz_split_open, fuzz_split_write, &input};
            int status = fs_csplit(&patterns, &io);
            assert(status >= 0 && status <= 2 && input.pieces <= 1 + 8u * 100001u);
            fs_csplit_free(&patterns);
        }
    }
#elif FUZZ_KIND == 17
    /* file magic and strings (task 664). */
    char kind[160];
    ft_identify(data, size < FT_PROBE_BYTES ? size : FT_PROBE_BYTES, kind, sizeof(kind));
    assert(strlen(kind) < sizeof(kind));
    struct ft_strings s;
    ft_strings_init(&s, size ? 1 + data[0] % 8 : 4, "dox"[size % 3]);
    size_t written = 0;
    assert(
        ft_strings_feed(&s, data, size, fuzz_strings_count, &written) &&
        ft_strings_end(&s, fuzz_strings_count, &written));
#elif FUZZ_KIND == 18
    /* iconv (task 665): every pair of encodings, the input split at a byte chosen from it. */
    for (int from = CC_UTF8; from < CC_NONE; ++from) {
        for (int to = CC_UTF8; to < CC_NONE; ++to) {
            struct cc_state s;
            cc_init(&s, (enum cc_encoding)from, (enum cc_encoding)to, size && data[0] & 1);
            size_t cut = size ? data[size - 1] % (size + 1) : 0, written = 0;
            int status = cc_convert(&s, data, cut, fuzz_iconv_count, &written);
            if (!status) { status = cc_convert(&s, data + cut, size - cut, fuzz_iconv_count, &written); }
            if (!status) { status = cc_finish(&s); }
            assert(status <= CC_UNENCODABLE && s.offset <= size && written <= 4 * size);
        }
    }
#elif FUZZ_KIND == 19
    /* dc programs on big integers (task 670), output counted, not kept. */
    static struct dc calc;
    size_t written = 0;
    dc_init(&calc, fuzz_dc_count, fuzz_dc_count, &written);
    assert(dc_run(&calc, (const char *)data, size) && dc_end(&calc));
    assert(calc.depth <= DC_STACK);
#elif FUZZ_KIND == 20
    /* Life RLE patterns and rules (task 671). */
    static struct life board;
    board.birth = board.survive = 0;
    life_init(&board, 40, 40, size & 1);
    if (life_load_rle(&board, (const char *)data, size, size % 7, size % 5)) {
        for (int g = 0; g < 4; ++g) { life_step(&board); }
        assert(life_population(&board) <= 40 * 40);
    }
#elif FUZZ_KIND == 21
    /* Markdown documents (task 672), rendered both ways. */
    size_t written = 0;
    assert(md_render((const char *)data, size, MD_HTML, fuzz_markdown_count, &written) || size > 65536);
    assert(md_render((const char *)data, size, MD_TEXT, fuzz_markdown_count, &written) || size > 65536);
#elif FUZZ_KIND == 22
    /* Netpbm and BMP readers (task 674), and a write of what they read. */
    static uint32_t pixels[65536];
    static unsigned char out[65536 * 4 + 64];
    uint32_t width, height;
    if (pnm_read(data, size, pixels, 65536, &width, &height)) {
        assert((uint64_t)width * height <= 65536);
        (void)pnm_write((char)('1' + size % 6), pixels, width, height, out, sizeof(out));
    }
    if (bmp_read(data, size, pixels, 65536, &width, &height)) {
        assert((uint64_t)width * height <= 65536);
        (void)bmp_write(pixels, width, height, out, sizeof(out));
    }
#elif FUZZ_KIND == 23
    /* JSON documents, RFC 6902 patches and RFC 7386 merges (task 675): a NUL separates the two values. */
    static struct jp_doc doc;
    size_t cut = 0;
    while (cut < size && data[cut]) { ++cut; }
    jp_init(&doc);
    int root = jp_parse(&doc, (const char *)data, cut);
    int change = cut < size ? jp_parse(&doc, (const char *)data + cut + 1, size - cut - 1) : -1;
    if (root >= 0 && change >= 0) {
        int patched = root;
        (void)jp_patch(&doc, &patched, change);
        int merged = jp_merge(&doc, root, change);
        assert(merged < 0 || merged < (int)JP_NODES);
        assert(jp_equal(&doc, root, root));
    }
#elif FUZZ_KIND == 24
    /* xxd dumps and their reverse (task 676): the input is dumped, reversed back and compared. */
    static struct xx_dump dump;
    static struct xx_reverse back;
    static struct fuzz_xxd sink, bytes; /* a megabyte each: not on the stack */
    sink.used = bytes.used = 0;
    xx_dump_init(
        &dump, size && data[0] & 1 ? XX_PLAIN : XX_DUMP, size ? data[0] % 40 : 0, size > 1 ? data[1] % 9 : 2, false, 0,
        NULL);
    assert(xx_dump_feed(&dump, data, size, fuzz_xxd_collect, &sink) && xx_dump_end(&dump, fuzz_xxd_collect, &sink));
    xx_reverse_init(&back, size && data[0] & 1);
    assert(
        xx_reverse_feed(&back, sink.data, sink.used, fuzz_xxd_collect, &bytes) &&
        xx_reverse_end(&back, fuzz_xxd_collect, &bytes));
    assert(sink.used == sizeof(sink.data) || (bytes.used == size && !memcmp(bytes.data, data, size)));
    /* Reversing arbitrary text must not fail either. */
    xx_reverse_init(&back, false);
    bytes.used = 0;
    assert(xx_reverse_feed(&back, (const char *)data, size, fuzz_xxd_collect, &bytes));
#elif FUZZ_KIND == 25
    /* column and tsort (task 666): the first byte picks the modes, the rest is the text. */
    static struct tb_table table;
    static struct tb_graph graph;
    static struct fuzz_tsort order;
    table.used = 0;
    table.lines = 0;
    for (size_t i = size ? 1 : 0, start = i; i <= size; ++i) {
        if (i == size || data[i] == '\n') {
            if (!tb_add_line(&table, (const char *)data + start, i - start)) { break; }
            start = i + 1;
        }
    }
    const char separators[3] = {size > 1 ? (char)data[1] : ',', size > 2 ? (char)data[2] : ';', 0};
    size_t written = 0;
    assert(tb_table(
        &table, size && data[0] & 1 ? separators : NULL, size && data[0] & 2 ? "|" : NULL, fuzz_tabulate_count,
        &written));
    assert(tb_fill(&table, size ? data[0] : 80, size && data[0] & 4, fuzz_tabulate_count, &written));
    /* tsort reads the same bytes as pairs of blank-separated names. */
    tb_graph_init(&graph);
    const uint8_t *name[2];
    size_t name_bytes[2];
    unsigned have = 0;
    for (size_t i = 0; i < size;) {
        while (i < size && fuzz_blank(data[i])) { ++i; }
        size_t begin = i;
        while (i < size && !fuzz_blank(data[i])) { ++i; }
        if (i == begin) { break; }
        name[have] = data + begin;
        name_bytes[have++] = i - begin;
        if (have == 2) {
            if (!tb_graph_pair(&graph, (const char *)name[0], name_bytes[0], (const char *)name[1], name_bytes[1])) {
                break;
            }
            have = 0;
        }
    }
    order.graph = &graph;
    order.lines = 0;
    int sorted = tb_tsort(&graph, fuzz_tsort_out, fuzz_tsort_ignore, &order);
    /* Every node is written exactly once; without a loop, every edge points forward. */
    assert((sorted == 0 || sorted == 1) && order.lines == graph.nodes);
    for (unsigned from = 0; !sorted && from < graph.nodes; ++from) {
        for (unsigned e = graph.first_edge[from]; e != TB_EDGES; e = graph.edge_next[e]) {
            assert(order.position[from] < order.position[graph.edge_to[e]]);
        }
    }
#elif FUZZ_KIND == 26
    /* look (task 669): the first line is the key, the rest the file; the first byte picks the modes. */
    size_t key_end = size ? 1 : 0;
    while (key_end < size && data[key_end] != '\n' && key_end < 64) { ++key_end; }
    char key[65];
    size_t key_bytes = key_end - (size ? 1 : 0);
    memcpy(key, data + (size ? 1 : 0), key_bytes);
    key[key_bytes] = 0;
    for (size_t i = 0; i < key_bytes; ++i) {
        if (!key[i]) { key[i] = 'a'; }
    }
    struct fuzz_look file = {data + key_end, size - key_end, 0};
    int found =
        lk_look(fuzz_look_read, file.size, key, size && data[0] & 1, size && data[0] & 2, fuzz_look_write, &file);
    assert((found == 0 && file.written) || (found == 1 && !file.written));
#elif FUZZ_KIND == 27
    /* Share lines (task 680): every line that parses formats back to the
     * same share, and the shares of one length are combined. */
    static uint8_t xs[255], rows[255 * 64], secret[64];
    unsigned count = 0;
    size_t bytes = 0;
    for (size_t at = 0; at < size && count < 255;) {
        size_t end = at;
        while (end < size && data[end] != '\n') { ++end; }
        uint8_t x, y[64], x2, y2[64];
        size_t n, n2;
        char text[4 + 2 * 64 + 1];
        if (shamir_parse((const char *)data + at, end - at, &x, y, sizeof(y), &n)) {
            assert(x && n && n <= sizeof(y));
            size_t length = shamir_format(x, y, n, text, sizeof(text));
            assert(length == end - at);
            assert(shamir_parse(text, length, &x2, y2, sizeof(y2), &n2) && x2 == x && n2 == n && !memcmp(y, y2, n));
            if (!count || n == bytes) {
                xs[count] = x;
                memcpy(rows + (size_t)count * n, y, n);
                bytes = n;
                ++count;
            }
        }
        at = end + 1;
    }
    bool distinct = true;
    for (unsigned i = 0; i < count; ++i) {
        for (unsigned j = 0; j < i; ++j) { distinct &= xs[i] != xs[j]; }
    }
    if (count) { assert(shamir_combine(xs, rows, count, bytes, secret) == distinct); }
#elif FUZZ_KIND == 28
    /* Bech32 strings, segwit addresses, Base58 and Base58Check (task 696):
     * whatever decodes encodes back to the same text, in lowercase for Bech32. */
    char hrp[BECH32_HRP_MAX + 1], text[1024], address[BECH32_MAX + 1];
    uint8_t values[BECH32_VALUES_MAX], program[40], bytes[BASE58_MAX + 4];
    size_t count = 0, n = 0;
    enum bech32_encoding encoding = bech32_decode((const char *)data, size, hrp, values, &count);
    if (encoding != BECH32_NONE) {
        assert(size <= BECH32_MAX && count <= BECH32_VALUES_MAX);
        assert(bech32_encode(text, sizeof(text), hrp, values, count, encoding));
        assert(fuzz_bech32_lower_equal(text, data, size));
        memcpy(address, data, size);
        address[size] = 0;
        unsigned version = 0;
        if (segwit_decode(&version, program, &n, hrp, address)) {
            assert(version <= 16 && n >= 2 && n <= 40);
            assert(segwit_encode(text, sizeof(text), hrp, version, program, n));
            assert(fuzz_bech32_lower_equal(text, data, size));
        }
    }
    if (base58_decode(bytes, &n, sizeof(bytes), (const char *)data, size)) {
        assert(n <= BASE58_MAX && base58_encode(text, sizeof(text), bytes, n));
        assert(strlen(text) == size && !memcmp(text, data, size));
    }
    if (base58check_decode(bytes, &n, sizeof(bytes), (const char *)data, size)) {
        assert(n <= BASE58_MAX && base58check_encode(text, sizeof(text), bytes, n));
        assert(strlen(text) == size && !memcmp(text, data, size));
    }
    /* Bytes as values and a program: encoding never overruns and decodes back. */
    if (size >= 2) {
        size_t take = size - 1 < 40 ? size - 1 : 40;
        if (segwit_encode(text, sizeof(text), "bc", data[0] % 17, data + 1, take)) {
            unsigned version = 99;
            assert(
                segwit_decode(&version, program, &n, "BC", text) && version == data[0] % 17 && n == take &&
                !memcmp(program, data + 1, take));
        }
    }
#elif FUZZ_KIND == 29
    /* Quoted-printable (task 698): arbitrary text decodes, encoded text
     * stays within its lines, and binary encodings decode back exactly. */
    static struct qp_encoder encoder;
    static struct qp_decoder decoder;
    static struct fuzz_qp text, back; /* 128 KiB each: not on the stack */
    if (size > 16384) { return 0; }
    bool quotetabs = size && data[0] & 1, header = size && data[0] & 2;
    size_t cut = size / 2;
    back.used = 0;
    qp_decode_init(&decoder, header);
    assert(qp_decode_feed(&decoder, (const char *)data, cut, fuzz_qp_collect, &back));
    assert(qp_decode_feed(&decoder, (const char *)data + cut, size - cut, fuzz_qp_collect, &back));
    assert(qp_decode_end(&decoder, fuzz_qp_collect, &back) && back.used <= size);
    for (int binary = 0; binary < 2; ++binary) {
        text.used = back.used = 0;
        qp_encode_init(&encoder, quotetabs, binary, header);
        assert(qp_encode_feed(&encoder, data, cut, fuzz_qp_collect, &text));
        assert(qp_encode_feed(&encoder, data + cut, size - cut, fuzz_qp_collect, &text));
        assert(qp_encode_end(&encoder, fuzz_qp_collect, &text));
        fuzz_qp_check_lines(&text);
        if (binary) {
            qp_decode_init(&decoder, header);
            assert(qp_decode_feed(&decoder, text.data, text.used, fuzz_qp_collect, &back));
            assert(qp_decode_end(&decoder, fuzz_qp_collect, &back));
            assert(back.used == size && !memcmp(back.data, data, size));
        }
    }
#elif FUZZ_KIND == 30
    /* uuencode and uudecode (task 697): arbitrary text decodes without
     * overruns, and every input survives both encodings. */
    static struct uu_decoder decoder;
    static struct uu_encoder encoder;
    static struct fuzz_uu text, back; /* 256 KiB each: not on the stack */
    if (size > 8192) { return 0; } /* a 2-byte line "M\n" decodes to 45 bytes */
    back.used = back.files = 0;
    uu_decode_init(&decoder);
    size_t cut = size / 3;
    if (uu_decode_feed(&decoder, (const char *)data, cut, fuzz_uu_begin, fuzz_uu_collect, &back) &&
        uu_decode_feed(&decoder, (const char *)data + cut, size - cut, fuzz_uu_begin, fuzz_uu_collect, &back)) {
        (void)uu_decode_end(&decoder, fuzz_uu_begin, fuzz_uu_collect, &back);
    }
    assert(back.used <= 32 * size);
    for (int base64 = 0; base64 < 2; ++base64) {
        text.used = back.used = back.files = 0;
        assert(uu_encode_begin(&encoder, base64, 0644, "fuzz name", fuzz_uu_collect, &text));
        assert(uu_encode_feed(&encoder, data, size, fuzz_uu_collect, &text));
        assert(uu_encode_end(&encoder, fuzz_uu_collect, &text));
        uu_decode_init(&decoder);
        assert(uu_decode_feed(&decoder, text.data, text.used, fuzz_uu_begin, fuzz_uu_collect, &back));
        assert(uu_decode_end(&decoder, fuzz_uu_begin, fuzz_uu_collect, &back));
        assert(back.files == 1 && back.used == size && !memcmp(back.data, data, size));
    }
#elif FUZZ_KIND == 31
    /* Intel HEX and S-records (task 699): what reads is written again in
     * both formats, read back to the same image and the same binary. */
    static struct hr_page pages[2][16];
    static struct hr_image image[2];
    static struct hr_reader reader;
    static struct hr_writer writer;
    static struct fuzz_hr text, first, second; /* a megabyte each: not on the stack */
    hr_image_init(&image[0], pages[0], 16);
    hr_reader_init(&reader);
    size_t cut = size / 2;
    if (hr_reader_feed(&reader, (const char *)data, cut, hr_image_put, &image[0]) &&
        hr_reader_feed(&reader, (const char *)data + cut, size - cut, hr_image_put, &image[0]) &&
        hr_reader_end(&reader, hr_image_put, &image[0])) {
        uint32_t low = 0;
        uint64_t end = 0;
        bool any = hr_image_range(&image[0], &low, &end);
        first.used = 0;
        if (any && end - low <= sizeof(first.data)) {
            assert(hr_image_binary(&image[0], 0xff, fuzz_hr_collect, &first) && first.used == end - low);
        }
        for (int format = 0; format < 2; ++format) {
            text.used = second.used = 0;
            uint64_t reach = any ? end : 0, entry = reader.have_start ? reader.start + 1ull : 0;
            hr_writer_init(
                &writer, format ? HR_SREC : HR_IHEX, size % 40, hr_srec_width(reach > entry ? reach : entry));
            assert(hr_write_begin(&writer, reader.header, fuzz_hr_collect, &text));
            assert(hr_image_emit(&image[0], &writer, fuzz_hr_collect, &text));
            assert(hr_write_end(&writer, reader.have_start, reader.start, fuzz_hr_collect, &text));
            static struct hr_reader again;
            hr_image_init(&image[1], pages[1], 16);
            hr_reader_init(&again);
            assert(hr_reader_feed(&again, text.data, text.used, hr_image_put, &image[1]));
            assert(hr_reader_end(&again, hr_image_put, &image[1]));
            assert(image[1].count == image[0].count);
            /* An S-record end of 0 reads as no start. */
            assert((again.have_start ? again.start : 0) == (reader.have_start ? reader.start : 0));
            if (any && end - low <= sizeof(first.data)) {
                assert(hr_image_binary(&image[1], 0xff, fuzz_hr_collect, &second));
                assert(second.used == first.used && !memcmp(second.data, first.data, first.used));
            }
        }
    }
#elif FUZZ_KIND == 32
    /* "WIDTH,POLY,INIT,REFIN,REFOUT,XOROUT" specifications (task 700): a
     * model that parses runs over the input whole and in two pieces. */
    struct crc_model model;
    if (crc_model_parse((const char *)data, size, &model)) {
        static struct crc whole, pieces;
        assert(model.width >= 1 && model.width <= 64);
        assert(crc_init(&whole, &model) && crc_init(&pieces, &model));
        crc_update(&whole, data, size);
        crc_update(&pieces, data, size / 2);
        crc_update(&pieces, data + size / 2, size - size / 2);
        assert(crc_final(&whole) == crc_final(&pieces));
        assert(model.width == 64 || !(crc_final(&whole) >> model.width));
    }
#elif FUZZ_KIND == 33
    /* X.509 fields and PEM (task 681): the input as DER, and as PEM whose
     * first certificate is printed too. A refused certificate writes nothing. */
    static uint8_t der[65536];
    size_t written = 0;
    if (!x509_info_print(data, size, fuzz_x509_info_count, &written)) { assert(!written); }
    size_t bytes = x509_info_pem((const char *)data, size, der, sizeof(der));
    assert(bytes <= sizeof(der) && bytes <= size);
    written = 0;
    if (bytes && !x509_info_print(der, bytes, fuzz_x509_info_count, &written)) { assert(!written); }
#elif FUZZ_KIND == 34
    /* Sudoku puzzle text (task 702): every puzzle read is solved, and what
     * the solver returns keeps the givens and repeats no digit. A character
     * that is not puzzle text is skipped, so reading goes on past it. */
    static struct sdk_solver solver;
    struct sdk_reader reader;
    uint8_t puzzle[SDK_CELLS], solution[SDK_CELLS];
    sdk_reader_init(&reader);
    size_t at = 0;
    unsigned puzzles = 0;
    while (at < size && puzzles < 8) {
        size_t used;
        int r = sdk_read(&reader, (const char *)data + at, size - at, &used, puzzle);
        assert(used <= size - at && (r >= 0 || used < size - at));
        at += used + (r < 0);
        if (r <= 0) { continue; }
        ++puzzles;
        for (unsigned i = 0; i < SDK_CELLS; ++i) { assert(puzzle[i] <= 9); }
        unsigned count = sdk_solve(&solver, puzzle, 2, solution);
        assert(count <= 2);
        assert(!count || (sdk_check(puzzle, solution) && !sdk_conflicts(puzzle, NULL)));
    }
#elif FUZZ_KIND == 35
    /* Edge lists (task 703): each line is parsed into a graph (directed when
     * the first byte is odd), then every algorithm runs and its results are
     * checked against each other. */
    static struct graph graph;
    static int64_t distance[GR_NODES];
    static int32_t previous[GR_NODES];
    static uint32_t list[GR_NODES], cycle_edges[GR_EDGES], cycle_nodes[GR_EDGES + 1];
    gr_init(&graph, size && (data[0] & 1));
    for (size_t at = 0; at < size;) {
        size_t end = at;
        while (end < size && data[end] != '\n') { ++end; }
        (void)gr_parse_line(&graph, (const char *)data + at, end - at);
        at = end + 1;
    }
    assert(graph.nodes <= GR_NODES && graph.edges <= GR_EDGES);
    unsigned count, trees, length;
    (void)gr_spanning(&graph, list, &count, &trees);
    assert(count + trees == graph.nodes);
    assert(gr_components(&graph, list) == trees);
    if (gr_cycle(&graph, cycle_edges, cycle_nodes, &length)) {
        assert(length >= 1 && length <= graph.nodes && cycle_nodes[0] == cycle_nodes[length]);
    }
    if (graph.nodes && gr_shortest(&graph, 0, distance, previous)) {
        for (unsigned n = 0; n < graph.nodes; ++n) {
            unsigned steps = gr_path(previous, 0, n, list);
            assert((steps == 0) == (distance[n] == GR_UNREACHABLE) && (!steps || list[steps - 1] == n));
        }
    }
#elif FUZZ_KIND == 36
    /* uhuff files (task 704): the input is decoded in two pieces, then
     * compressed and expanded back byte for byte. */
    static struct hf_decoder decoder;
    static struct hf_encoder encoder;
    static struct fuzz_huff packed, back; /* two megabytes each: not on the stack */
    hf_decode_init(&decoder);
    back.used = 0;
    size_t cut = size ? data[0] % (size + 1) : 0;
    enum hf_status status = hf_decode(&decoder, data, cut, fuzz_huff_collect, &back);
    if (status == HF_OK) { status = hf_decode(&decoder, data + cut, size - cut, fuzz_huff_collect, &back); }
    if (status == HF_OK) { status = hf_decode_end(&decoder, fuzz_huff_collect, &back); }
    assert(status != HF_OK || back.used == decoder.size);
    assert(status == HF_OK || hf_decode(&decoder, data, size, fuzz_huff_collect, &back) == status); /* errors stick */
    uint64_t freq[HF_SYMBOLS] = {0};
    uint8_t length[HF_SYMBOLS];
    hf_count(freq, data, size);
    hf_lengths(freq, length);
    packed.used = back.used = 0;
    assert(hf_encode_begin(&encoder, length, size, hf_crc32(0, data, size), fuzz_huff_collect, &packed));
    assert(hf_encode(&encoder, data, size) && hf_encode_end(&encoder));
    assert(packed.used == hf_compressed_size(freq, length));
    hf_decode_init(&decoder);
    assert(hf_decode(&decoder, packed.data, packed.used, fuzz_huff_collect, &back) == HF_OK);
    assert(hf_decode_end(&decoder, fuzz_huff_collect, &back) == HF_OK);
    assert(back.used == size && !memcmp(back.data, data, size));
#elif FUZZ_KIND == 37
    /* rgrep (task 707): the first line is an --include glob, the second a
     * regular expression, the rest a file; the first byte picks the flags.
     * Every later line is also matched against the glob. */
    static char text[(1 << 16) + 1];
    static struct rgrep grep;
    size_t n = size < sizeof(text) - 1 ? size : sizeof(text) - 1;
    memcpy(text, data, n);
    text[n] = 0;
    char *end = text + n, *pattern = memchr(text, '\n', n);
    if (pattern) {
        *pattern++ = 0;
        char *body = memchr(pattern, '\n', (size_t)(end - pattern));
        if (body) {
            *body++ = 0;
        } else {
            body = end; /* text[n] ends the pattern */
        }
        unsigned flags = data[0];
        struct rg_options options = {
            .extended = flags & 1,
            .icase = flags & 2,
            .invert = flags & 4,
            .numbers = flags & 8,
            .names_only = flags & 16,
            .count = flags & 32};
        options.include[0] = text;
        options.includes = 1;
        size_t written = 0;
        if (rg_init(&grep, pattern, &options, fuzz_rgrep_count, &written) == 0) {
            rg_file_begin(&grep, "fuzz");
            for (char *line = body; line < end;) {
                char *newline = memchr(line, '\n', (size_t)(end - line));
                size_t bytes = newline ? (size_t)(newline - line) : (size_t)(end - line);
                line[bytes] = 0;
                (void)rg_wanted(&grep, line);
                if (rg_line(&grep, line, bytes) <= 0) { break; }
                line += bytes + 1;
            }
            assert(rg_file_end(&grep));
            assert(grep.selected <= grep.line && grep.total == grep.selected);
            rg_free(&grep);
        }
    } else {
        (void)rg_glob(text, text);
    }
#elif FUZZ_KIND == 38
    /* jfmt (task 692): a document is read, written in four styles, and the
     * compact sorted form is read again and must come back unchanged. */
    static struct jf_node nodes[6 * 16384 / 2 + 34];
    static char text[6 * 16384 + 64];
    static struct jf_doc doc;
    static struct fuzz_jfmt first, second;
    if (size <= 16384) {
        /* The documented budget: half a node per byte, text as large as the input. */
        jf_init(&doc, nodes, (uint32_t)(size / 2 + 2), text, size + 1);
        enum jf_status status = jf_parse(&doc, (const char *)data, size);
        assert(status != JF_FULL);
        if (status == JF_OK) {
            for (int style = 0; style < 4; ++style) {
                struct jf_style s = {style == 1 ? -1 : style, style == 3, (style & 1) != 0, style < 2};
                first.used = 0;
                first.full = false;
                assert(jf_write(&doc, &s, fuzz_jfmt_collect, &first) && first.used && !first.full);
            }
            struct jf_style compact = {-1, false, true, true};
            first.used = 0;
            assert(jf_write(&doc, &compact, fuzz_jfmt_collect, &first) && !first.full);
            /* Like json.dumps, an overflowing number is written as Infinity,
             * which strict JSON refuses: only other output must read back. */
            bool infinite = false;
            for (size_t i = 0; i + 8 <= first.used && !infinite; ++i) {
                infinite = !memcmp(first.data + i, "Infinity", 8);
            }
            if (!infinite) {
                jf_init(&doc, nodes, (uint32_t)(first.used / 2 + 2), text, first.used + 1);
                assert(jf_parse(&doc, first.data, first.used) == JF_OK);
                second.used = 0;
                second.full = false;
                assert(jf_write(&doc, &compact, fuzz_jfmt_collect, &second));
                assert(second.used == first.used && !memcmp(second.data, first.data, first.used));
            }
        } else {
            assert(doc.error.message && doc.error.offset <= size && doc.error.line && doc.error.column);
        }
    }
#elif FUZZ_KIND == 39
    /* units (task 693): VALUE, FROM and TO separated by NUL bytes, and a
     * digit count from the last byte. */
    if (size <= 512) {
        static char copy[3][520];
        size_t at = 0;
        for (int field = 0; field < 3; ++field) {
            size_t n = 0;
            while (at < size && data[at]) { copy[field][n++] = (char)data[at++]; }
            copy[field][n] = 0;
            at += at < size;
        }
        char out[UN_RESULT_BYTES + 1];
        memset(out, 'x', sizeof(out));
        unsigned digits = size ? data[size - 1] % (UN_DIGITS_MAX + 2) : 10;
        enum un_status status = un_convert(copy[0], copy[1], copy[2], digits, out);
        assert(status <= UN_MISMATCH && memchr(out, 0, UN_RESULT_BYTES) && out[UN_RESULT_BYTES] == 'x');
        assert(status != UN_OK || (out[0] && strlen(out) <= 2 + UN_DIGITS_MAX + 8));
        enum un_kind kind;
        if (un_kind_of(copy[1], &kind)) {
            size_t written = 0;
            assert(kind < UN_KINDS && un_list(kind, fuzz_units_count, &written) && written);
        }
    }
#elif FUZZ_KIND == 40
    /* numfmt (task 694): the first byte picks the options, the rest is a line. */
    if (size && size <= 4096) {
        struct nf_options o;
        nf_defaults(&o);
        o.from = (enum nf_scale)(data[0] % 5);
        o.to = (enum nf_scale)(data[0] / 5 % 4);
        o.round = (enum nf_round)(data[0] / 20 % 5);
        o.padding = data[0] & 0x80 ? (data[0] & 1 ? -9 : 9) : 0;
        o.suffix = data[0] & 0x40 ? "B" : NULL;
        o.to_unit = data[0] & 0x20 ? 7 : 1;
        char error[NF_OUTPUT_BYTES];
        size_t written = 0;
        enum nf_status status = nf_line(&o, (const char *)data + 1, size - 1, fuzz_numfmt_count, &written, error);
        assert(status == NF_OK ? written >= 1 : strlen(error) < NF_OUTPUT_BYTES && error[0]);
    }
#elif FUZZ_KIND == 41
    /* sort keys and uniq fields (task 695): the first line holds options
     * (words such as "-nr", "-k2,3b" or "-t:"), the rest are the lines. */
    if (size <= 8192) {
        static char copy[8193];
        memcpy(copy, data, size);
        copy[size] = 0;
        size_t n = 0;
        while (n < size && copy[n] != '\n' && copy[n]) { ++n; }
        static struct sk_order order;
        sk_init(&order);
        char words[8][64];
        unsigned count = 0;
        for (size_t at = 0; at < n && count < 8;) {
            while (at < n && copy[at] == ' ') { ++at; }
            size_t k = 0;
            while (at < n && copy[at] != ' ' && k < 63) { words[count][k++] = copy[at++]; }
            words[count][k] = 0;
            if (k) { ++count; }
            while (at < n && copy[at] != ' ') { ++at; }
        }
        bool valid = true, took;
        for (unsigned i = 0; i < count && valid; i += 1 + took) {
            valid = !sk_argument(&order, words[i], i + 1 < count ? words[i + 1] : NULL, &took);
        }
        struct uq_options u;
        uq_init(&u);
        for (unsigned i = 0; i < count; i += 1 + took) {
            if (uq_argument(&u, words[i], i + 1 < count ? words[i + 1] : NULL, &took)) { break; }
        }
        sk_finish(&order);
        static struct fuzz_sort s;
        s.order = &order;
        uint32_t index[64], temp[64];
        size_t lines = 0;
        for (size_t at = n + (n < size); at < size && lines < 64; ++lines) {
            size_t end = at;
            while (end < size && copy[end] != '\n') { ++end; }
            s.text[lines] = copy + at;
            s.bytes[lines] = end - at;
            index[lines] = (uint32_t)lines;
            at = end + 1;
        }
        if (valid) {
            sk_merge_sort(index, temp, lines, fuzz_sort_compare, &s);
            for (size_t i = 0; i < lines; ++i) {
                int self = fuzz_sort_compare(&s, index[i], index[i]);
                assert(!self);
                if (i) {
                    int forward = fuzz_sort_compare(&s, index[i - 1], index[i]);
                    int backward = fuzz_sort_compare(&s, index[i], index[i - 1]);
                    assert(forward <= 0 && (forward < 0) == (backward > 0));
                }
            }
        }
        for (size_t i = 0; i < lines; ++i) { assert(uq_same(&u, s.text[i], s.bytes[i], s.text[i], s.bytes[i])); }
    }
#elif FUZZ_KIND == 42
    /* ustats (task 705): the first byte picks decimals, method and
     * percentiles; blank-separated words are the numbers. */
    if (size && size <= 16384) {
        static us_value values[4096];
        static uint32_t index[4096], temp[4096];
        struct us_options o;
        us_defaults(&o);
        o.decimals = data[0] % (US_DECIMALS_MAX + 1);
        o.inclusive = data[0] & 0x80;
        o.count = 1 + data[0] % US_PERCENTILES;
        for (unsigned i = 0; i < o.count; ++i) { o.percentiles[i] = 1 + (data[0] * 7u + i * 13u) % 99; }
        size_t n = 0;
        for (size_t at = 1; at < size && n < 4096;) {
            while (at < size && (data[at] == ' ' || data[at] == '\n')) { ++at; }
            size_t start = at;
            while (at < size && data[at] != ' ' && data[at] != '\n') { ++at; }
            if (at > start && us_parse((const char *)data + start, at - start, &values[n])) { ++n; }
        }
        size_t written = 0;
        if (n) { assert(us_report(values, n, index, temp, &o, fuzz_ustats_count, &written) && written); }
    }
#elif FUZZ_KIND == 43
    /* C sources (task 687): every tag is an identifier inside the pool, and
     * both tags-file forms come out sorted by name. */
    static struct ct_index tags;
    size_t written = 0;
    ct_init(&tags);
    assert(ct_scan(&tags, "f.c", (const char *)data, size) || tags.full);
    for (unsigned i = 0; i < tags.count; ++i) {
        const struct ct_tag *tag = &tags.tags[i];
        char first = tags.pool[tag->name];
        assert(tag->name_bytes && tag->name + tag->name_bytes <= tags.used && tag->line >= 1);
        assert((first >= 'a' && first <= 'z') || (first >= 'A' && first <= 'Z') || first == '_' || first == '$');
        assert(
            tag->kind == 'd' || tag->kind == 'e' || tag->kind == 'f' || tag->kind == 'g' || tag->kind == 's' ||
            tag->kind == 't' || tag->kind == 'u');
    }
    assert(ct_emit(&tags, false, fuzz_utags_count, &written));
    assert(ct_emit(&tags, true, fuzz_utags_count, &written));
    for (unsigned i = 1; i < tags.count; ++i) {
        const struct ct_tag *a = &tags.tags[tags.order[i - 1]], *b = &tags.tags[tags.order[i]];
        size_t n = a->name_bytes < b->name_bytes ? a->name_bytes : b->name_bytes;
        int order = memcmp(tags.pool + a->name, tags.pool + b->name, n);
        assert(order < 0 || (!order && a->name_bytes <= b->name_bytes));
    }
#elif FUZZ_KIND == 44
    /* Source files in every language (task 688): each line is counted once,
     * and the size of the pieces the input arrives in changes nothing. */
    uint64_t lines = 0;
    for (size_t i = 0; i < size; ++i) { lines += data[i] == '\n'; }
    lines += size && data[size - 1] != '\n';
    for (int language = 0; language < SL_LANGUAGES; ++language) {
        struct sl_counts whole = fuzz_uloc_count((enum sl_language)language, data, size, size ? size : 1);
        struct sl_counts small = fuzz_uloc_count((enum sl_language)language, data, size, 1 + size % 13);
        assert(whole.files == 1 && whole.blank + whole.comment + whole.code == lines);
        assert(small.blank == whole.blank && small.comment == whole.comment && small.code == whole.code);
    }
#elif FUZZ_KIND == 45
    /* TAP streams (task 689): every test is counted once, in one class, and
     * the pieces the stream arrives in change nothing. */
    static struct ut_tap whole, small;
    bool ok = fuzz_utest_read(&whole, data, size, size ? size : 1);
    bool again = fuzz_utest_read(&small, data, size, 1 + size % 7);
    assert(ok == again && whole.tests == small.tests && whole.failed == small.failed && whole.planned == small.planned);
    assert(whole.passed + whole.failed + whole.skipped + whole.todo == whole.tests);
    assert(!ok || (whole.plan_seen && whole.tests == whole.planned && !whole.failed));
#elif FUZZ_KIND == 46
    /* Maze text (task 690): a read maze renders with its shortest path and
     * reads back the same; a maze generated from the input's bytes is perfect. */
    static struct mz_maze maze, again;
    static uint32_t path[MZ_CELLS];
    static struct fuzz_maze_text text;
    if (mz_parse(&maze, (const char *)data, size)) {
        unsigned cells = maze.width * maze.height;
        unsigned length = mz_solve(&maze, 0, cells - 1, path);
        assert(length <= cells && (!length || (path[0] == 0 && path[length - 1] == cells - 1)));
        for (unsigned i = 0; i + 1 < length; ++i) { assert(mz_passage(&maze, path[i], path[i + 1])); }
        text.used = 0;
        assert(mz_render(&maze, path, length, fuzz_maze_collect, &text));
        assert(mz_parse(&again, text.data, text.used) && again.width == maze.width && again.height == maze.height);
        assert(!memcmp(maze.open, again.open, cells));
    }
    if (size >= 3) {
        uint64_t seed = 0;
        memcpy(&seed, data, size < 8 ? size : 8);
        assert(mz_generate(&maze, 1 + data[0] % 40, 1 + data[1] % 40, data[2] & 1 ? MZ_PRIM : MZ_BACKTRACKER, seed));
        assert(mz_perfect(&maze));
    }
#elif FUZZ_KIND == 47
    /* C declarations and cdecl English (task 706): whatever either side
     * accepts round-trips, C -> English -> C -> English giving the same
     * English both times. */
    static struct fuzz_cdecl_text english, c, again;
    const char *error;
    for (int side = 0; side < 2; ++side) {
        english.used = c.used = again.used = 0;
        bool ok = side ? cd_declare((const char *)data, size, fuzz_cdecl_collect, &c, &error)
                       : cd_explain((const char *)data, size, fuzz_cdecl_collect, &english, &error);
        if (!ok) { continue; }
        if (side) { assert(cd_explain(c.data, c.used, fuzz_cdecl_collect, &english, &error)); }
        c.used = 0;
        assert(cd_declare(english.data, english.used, fuzz_cdecl_collect, &c, &error));
        assert(cd_explain(c.data, c.used, fuzz_cdecl_collect, &again, &error));
        assert(again.used == english.used && !memcmp(again.data, english.data, english.used));
    }
#endif
    return 0;
}

#ifdef FUZZ_STANDALONE
#include <stdio.h>
#include <stdlib.h>
static uint32_t state = 512;
static uint32_t next_random(void)
{
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return state;
}

int main(int argc, char **argv)
{
    static uint8_t seed[1048576], input[1048576];
    if (argc < 3) { return 2; }
    unsigned runs = (unsigned)strtoul(argv[1], NULL, 10);
    if (!runs) { return 2; }
    for (int file = 2; file < argc; ++file) {
        FILE *stream = fopen(argv[file], "rb");
        if (!stream) { return 2; }
        size_t bytes = fread(seed, 1, sizeof(seed), stream);
        if (ferror(stream)) {
            fclose(stream);
            return 2;
        }
        fclose(stream);
        for (unsigned run = 0; run < runs / (unsigned)(argc - 2) + (file == 2 ? runs % (unsigned)(argc - 2) : 0);
             ++run) {
            memcpy(input, seed, bytes);
            size_t size = bytes;
            if (run && size) {
                unsigned changes = 1 + next_random() % 4;
                for (unsigned i = 0; i < changes; ++i) {
                    size_t offset = next_random() % size;
                    input[offset] ^= (uint8_t)(1u << (next_random() % 8));
                }
                if (!(run % 5)) { size = next_random() % size; }
                if (!(run % 7) && size < sizeof(input)) { input[size++] = (uint8_t)next_random(); }
            }
            printf("%s case=%u\n", argv[file], run);
            fflush(stdout);
            LLVMFuzzerTestOneInput(input, size);
        }
    }
    return 0;
}
#endif
