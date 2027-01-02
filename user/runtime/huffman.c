/* uhuff (task 704); see huffman.h for the file format. Code lengths come
 * from Huffman's algorithm by repeated selection of the two lightest trees
 * (at most 256 leaves, so O(n^2) is cheap). Codes are canonical: within a
 * length they count up in byte order, and the first code of each length is
 * the last one of the length before, plus one, doubled. The decoder reads a
 * bit at a time as zlib's puff does, keeping only the code so far, the
 * first code of its length and the index of that code in the table. */
#include "huffman.h"

static const uint32_t crc_nibble[16] = {0x00000000, 0x1db71064, 0x3b6e20c8, 0x26d930ac, 0x76dc4190, 0x6b6b51f4,
                                        0x4db26158, 0x5005713c, 0xedb88320, 0xf00f9344, 0xd6d6a3e8, 0xcb61b38c,
                                        0x9b64c2b0, 0x86d3d2d4, 0xa00ae278, 0xbdbdf21c};

uint32_t hf_crc32(uint32_t crc, const void *data, size_t bytes)
{
    const unsigned char *p = data;
    crc = ~crc;
    for (size_t i = 0; i < bytes; ++i) {
        crc ^= p[i];
        crc = (crc >> 4) ^ crc_nibble[crc & 15];
        crc = (crc >> 4) ^ crc_nibble[crc & 15];
    }
    return ~crc;
}

void hf_count(uint64_t freq[HF_SYMBOLS], const void *data, size_t bytes)
{
    const unsigned char *p = data;
    for (size_t i = 0; i < bytes; ++i) { ++freq[p[i]]; }
}

/* Huffman's algorithm on nonzero weights; returns the longest length. */
static unsigned build(const uint64_t weight[HF_SYMBOLS], uint8_t length[HF_SYMBOLS])
{
    uint64_t w[2 * HF_SYMBOLS];
    uint16_t parent[2 * HF_SYMBOLS], leaf[HF_SYMBOLS];
    bool alive[2 * HF_SYMBOLS];
    unsigned n = 0;
    for (unsigned s = 0; s < HF_SYMBOLS; ++s) {
        if (!weight[s]) { continue; }
        leaf[n] = (uint16_t)s;
        w[n] = weight[s];
        alive[n] = true;
        ++n;
    }
    unsigned nodes = n;
    for (unsigned merge = 1; merge < n; ++merge) {
        unsigned a = nodes, b = nodes;
        for (unsigned i = 0; i < nodes; ++i) {
            if (!alive[i]) { continue; }
            if (a == nodes || w[i] < w[a]) {
                b = a;
                a = i;
            } else if (b == nodes || w[i] < w[b]) {
                b = i;
            }
        }
        alive[a] = alive[b] = false;
        parent[a] = parent[b] = (uint16_t)nodes;
        w[nodes] = w[a] + w[b];
        alive[nodes++] = true;
    }
    unsigned longest = 0;
    for (unsigned i = 0; i < n; ++i) {
        unsigned depth = 0;
        for (unsigned at = i; at != nodes - 1; at = parent[at]) { ++depth; }
        length[leaf[i]] = (uint8_t)depth;
        if (depth > longest) { longest = depth; }
    }
    return longest;
}

void hf_lengths(const uint64_t freq[HF_SYMBOLS], uint8_t length[HF_SYMBOLS])
{
    uint64_t weight[HF_SYMBOLS];
    unsigned used = 0, only = 0;
    for (unsigned s = 0; s < HF_SYMBOLS; ++s) {
        weight[s] = freq[s];
        length[s] = 0;
        if (freq[s]) {
            ++used;
            only = s;
        }
    }
    if (used == 1) { length[only] = 1; }
    if (used < 2) { return; }
    /* Halving keeps every weight at least 1 and ends at equal weights (depth 8). */
    while (build(weight, length) > HF_MAX_BITS) {
        for (unsigned s = 0; s < HF_SYMBOLS; ++s) { weight[s] = weight[s] ? weight[s] / 2 + (weight[s] & 1) : 0; }
    }
}

uint64_t hf_code_bits(const uint64_t freq[HF_SYMBOLS], const uint8_t length[HF_SYMBOLS])
{
    uint64_t bits = 0;
    for (unsigned s = 0; s < HF_SYMBOLS; ++s) { bits += freq[s] * length[s]; }
    return bits;
}

/* log2(x) for x >= 1 with 20 fraction bits, by repeated squaring. */
static uint64_t log2_q20(uint64_t x)
{
    unsigned k = 63;
    while (!(x >> k)) { --k; }
    uint64_t y = k >= 31 ? x >> (k - 31) : x << (31 - k); /* x / 2^k with 31 fraction bits */
    uint64_t result = (uint64_t)k << 20;
    for (int bit = 19; bit >= 0; --bit) {
        y = (y * y) >> 31;
        if (y >= (uint64_t)1 << 32) {
            y >>= 1;
            result |= (uint64_t)1 << bit;
        }
    }
    return result;
}

uint64_t hf_entropy_q20(const uint64_t freq[HF_SYMBOLS])
{
    uint64_t total = 0, sum = 0;
    for (unsigned s = 0; s < HF_SYMBOLS; ++s) { total += freq[s]; }
    if (!total) { return 0; }
    uint64_t whole = log2_q20(total);
    for (unsigned s = 0; s < HF_SYMBOLS; ++s) {
        if (!freq[s]) { continue; }
        uint64_t part = log2_q20(freq[s]);
        sum += freq[s] * (part < whole ? whole - part : 0);
    }
    return sum / total;
}

/* Counts of each length and the bytes in canonical order; false unless the
 * lengths form a complete code (or a single 1-bit code). */
static bool canonical(
    const uint8_t length[HF_SYMBOLS], uint16_t count[HF_MAX_BITS + 1], uint8_t symbol[HF_SYMBOLS], unsigned *symbols,
    unsigned *longest)
{
    unsigned n = 0, m = 0;
    for (unsigned l = 0; l <= HF_MAX_BITS; ++l) { count[l] = 0; }
    for (unsigned s = 0; s < HF_SYMBOLS; ++s) {
        if (length[s] > HF_MAX_BITS) { return false; }
        if (!length[s]) { continue; }
        ++count[length[s]];
        ++n;
        if (length[s] > m) { m = length[s]; }
    }
    if (!n) { return false; }
    uint64_t kraft = 0;
    for (unsigned l = 1; l <= m; ++l) { kraft += (uint64_t)count[l] << (m - l); }
    if (kraft != (uint64_t)1 << m && !(n == 1 && m == 1)) { return false; }
    unsigned at = 0;
    for (unsigned l = 1; l <= m; ++l) {
        for (unsigned s = 0; s < HF_SYMBOLS; ++s) {
            if (length[s] == l) { symbol[at++] = (uint8_t)s; }
        }
    }
    *symbols = n;
    *longest = m;
    return true;
}

static bool flush_out(struct hf_encoder *e)
{
    bool ok = !e->used || e->write(e->context, e->out, e->used);
    e->used = 0;
    return ok;
}

static bool put(struct hf_encoder *e, unsigned char byte)
{
    e->out[e->used++] = byte;
    return e->used < HF_BUFFER || flush_out(e);
}

static bool put_le(struct hf_encoder *e, uint64_t value, unsigned bytes)
{
    bool ok = true;
    for (unsigned i = 0; i < bytes; ++i) { ok = ok && put(e, (unsigned char)(value >> (8 * i))); }
    return ok;
}

bool hf_encode_begin(
    struct hf_encoder *e, const uint8_t length[HF_SYMBOLS], uint64_t size, uint32_t crc, hf_write write, void *context)
{
    e->write = write;
    e->context = context;
    e->used = e->pending = 0;
    e->bits = e->coded = 0;
    e->size = size;
    for (unsigned s = 0; s < HF_SYMBOLS; ++s) { e->length[s] = 0; }
    bool ok = put(e, 'U') && put(e, 'H') && put(e, 'F') && put(e, '1') && put_le(e, size, 8) && put_le(e, crc, 4);
    if (!size) { return ok; }
    uint16_t count[HF_MAX_BITS + 1];
    uint8_t symbol[HF_SYMBOLS];
    unsigned n, m;
    if (!canonical(length, count, symbol, &n, &m)) { return false; }
    ok = ok && put(e, (unsigned char)(n - 1)) && put(e, (unsigned char)m);
    for (unsigned l = 1; l < m; ++l) { ok = ok && put(e, (unsigned char)count[l]); }
    for (unsigned i = 0; i < n; ++i) { ok = ok && put(e, symbol[i]); }
    uint32_t code = 0;
    for (unsigned l = 1, at = 0; l <= m; ++l, code <<= 1) {
        for (unsigned k = 0; k < count[l]; ++k) {
            e->code[symbol[at]] = code++;
            e->length[symbol[at++]] = (uint8_t)l;
        }
    }
    return ok;
}

bool hf_encode(struct hf_encoder *e, const void *data, size_t bytes)
{
    const unsigned char *p = data;
    for (size_t i = 0; i < bytes; ++i) {
        unsigned l = e->length[p[i]];
        if (!l) { return false; }
        e->bits = (e->bits << l) | e->code[p[i]];
        e->pending += l;
        while (e->pending >= 8) {
            e->pending -= 8;
            if (!put(e, (unsigned char)(e->bits >> e->pending))) { return false; }
        }
        e->bits &= ((uint64_t)1 << e->pending) - 1;
    }
    e->coded += bytes;
    return true;
}

bool hf_encode_end(struct hf_encoder *e)
{
    bool ok = !e->pending || put(e, (unsigned char)(e->bits << (8 - e->pending)));
    e->pending = 0;
    return flush_out(e) && ok && e->coded == e->size;
}

uint64_t hf_compressed_size(const uint64_t freq[HF_SYMBOLS], const uint8_t length[HF_SYMBOLS])
{
    unsigned n = 0, m = 0;
    for (unsigned s = 0; s < HF_SYMBOLS; ++s) {
        if (!freq[s]) { continue; }
        ++n;
        if (length[s] > m) { m = length[s]; }
    }
    return n ? HF_FIXED + 2 + (m - 1) + n + (hf_code_bits(freq, length) + 7) / 8 : HF_FIXED;
}

const char *hf_status_text(enum hf_status status)
{
    switch (status) {
        case HF_OK: return "ok";
        case HF_BAD_MAGIC: return "not a uhuff file";
        case HF_BAD_TABLE: return "bad code table";
        case HF_TRUNCATED: return "truncated";
        case HF_TRAILING: return "data after the end";
        case HF_BAD_PADDING: return "nonzero bits after the last code";
        case HF_BAD_CODE: return "a code that is not in the table";
        case HF_BAD_CRC: return "CRC mismatch";
        default: return "write failed";
    }
}

void hf_decode_init(struct hf_decoder *d)
{
    d->status = HF_OK;
    d->header_used = 0;
    d->header_need = HF_FIXED;
    d->stage = 0;
    d->size = d->produced = 0;
    d->crc = d->expected_crc = 0;
    d->code = d->first = d->index = d->length = 0;
    d->table_ready = d->done = false;
    d->used = 0;
}

static enum hf_status fail(struct hf_decoder *d, enum hf_status status) { return d->status = status; }

static uint64_t get_le(const unsigned char *p, unsigned bytes)
{
    uint64_t value = 0;
    for (unsigned i = bytes; i--;) { value = value << 8 | p[i]; }
    return value;
}

/* The header so far holds header_need bytes: parse the next part. */
static enum hf_status header_step(struct hf_decoder *d)
{
    const unsigned char *h = d->header;
    if (d->stage == 0) {
        if (h[0] != 'U' || h[1] != 'H' || h[2] != 'F' || h[3] != '1') { return HF_BAD_MAGIC; }
        d->size = get_le(h + 4, 8);
        d->expected_crc = (uint32_t)get_le(h + 12, 4);
        if (!d->size) { d->table_ready = d->done = true; }
        d->header_need += 2;
    } else if (d->stage == 1) {
        d->symbols = h[HF_FIXED] + 1u;
        d->longest = h[HF_FIXED + 1];
        if (!d->longest || d->longest > HF_MAX_BITS) { return HF_BAD_TABLE; }
        d->header_need += d->longest - 1 + d->symbols;
    } else {
        unsigned sum = 0, m = d->longest, n = d->symbols;
        d->count[0] = 0;
        for (unsigned l = 1; l < m; ++l) {
            d->count[l] = h[HF_FIXED + 1 + l];
            sum += d->count[l];
        }
        if (sum >= n) { return HF_BAD_TABLE; }
        d->count[m] = (uint16_t)(n - sum);
        uint64_t kraft = 0;
        for (unsigned l = 1; l <= m; ++l) { kraft += (uint64_t)d->count[l] << (m - l); }
        if (kraft != (uint64_t)1 << m && !(n == 1 && m == 1)) { return HF_BAD_TABLE; }
        const unsigned char *list = h + HF_FIXED + 1 + m;
        uint32_t seen[HF_SYMBOLS / 32] = {0};
        for (unsigned l = 1, at = 0; l <= m; ++l) {
            for (unsigned k = 0; k < d->count[l]; ++k, ++at) {
                unsigned s = list[at];
                if ((seen[s / 32] >> (s % 32)) & 1 || (k && s <= list[at - 1])) { return HF_BAD_TABLE; }
                seen[s / 32] |= 1u << (s % 32);
                d->symbol[at] = (uint8_t)s;
            }
        }
        d->table_ready = true;
    }
    ++d->stage;
    return HF_OK;
}

static enum hf_status flush_in(struct hf_decoder *d, hf_write write, void *context)
{
    if (!d->used) { return HF_OK; }
    d->crc = hf_crc32(d->crc, d->out, d->used);
    bool ok = !write || write(context, d->out, d->used);
    d->used = 0;
    return ok ? HF_OK : HF_WRITE_FAILED;
}

enum hf_status hf_decode(struct hf_decoder *d, const void *data, size_t bytes, hf_write write, void *context)
{
    const unsigned char *p = data;
    for (size_t i = 0; i < bytes && !d->status;) {
        if (!d->table_ready) {
            while (i < bytes && d->header_used < d->header_need) { d->header[d->header_used++] = p[i++]; }
            if (d->header_used == d->header_need) { (void)fail(d, header_step(d)); }
            continue;
        }
        if (d->done) { return fail(d, HF_TRAILING); }
        unsigned byte = p[i++];
        for (int bit = 7; bit >= 0; --bit) {
            if (d->produced == d->size) {
                if (byte & ((1u << (bit + 1)) - 1)) { return fail(d, HF_BAD_PADDING); }
                break;
            }
            d->code |= (byte >> bit) & 1;
            unsigned count = d->count[++d->length];
            if (d->code - d->first < count) {
                d->out[d->used++] = d->symbol[d->index + d->code - d->first];
                ++d->produced;
                d->code = d->first = d->index = d->length = 0;
                if (d->used == HF_BUFFER && flush_in(d, write, context)) { return fail(d, HF_WRITE_FAILED); }
            } else if (d->length == d->longest) {
                return fail(d, HF_BAD_CODE);
            } else {
                d->index += count;
                d->first = (d->first + count) << 1;
                d->code <<= 1;
            }
        }
        if (d->produced == d->size) { d->done = true; }
    }
    return d->status;
}

enum hf_status hf_decode_end(struct hf_decoder *d, hf_write write, void *context)
{
    if (d->status) { return d->status; }
    if (!d->table_ready || d->produced < d->size) { return fail(d, HF_TRUNCATED); }
    if (flush_in(d, write, context)) { return fail(d, HF_WRITE_FAILED); }
    return d->crc == d->expected_crc ? HF_OK : fail(d, HF_BAD_CRC);
}
