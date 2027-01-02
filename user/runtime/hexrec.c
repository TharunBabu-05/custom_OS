/* uihex (task 699): Intel HEX and Motorola S-records. */
#include "hexrec.h"

static const char hex_digits[] = "0123456789ABCDEF";

static int hex_value(char c)
{
    if (c >= '0' && c <= '9') { return c - '0'; }
    if (c >= 'A' && c <= 'F') { return c - 'A' + 10; }
    if (c >= 'a' && c <= 'f') { return c - 'a' + 10; }
    return -1;
}

void hr_reader_init(struct hr_reader *r)
{
    r->format = HR_IHEX;
    r->format_known = r->ended = r->have_start = r->segment = false;
    r->base = r->start = 0;
    r->line_number = r->records = 0;
    r->error = 0;
    r->used = r->header_bytes = 0;
    r->header[0] = 0;
}

static bool fail(struct hr_reader *r, const char *error)
{
    r->error = error;
    return false;
}

static bool ihex_record(struct hr_reader *r, const uint8_t *b, size_t n, hr_data data, void *context)
{
    if (n < 5 || n != (size_t)b[0] + 5) { return fail(r, "bad length"); }
    unsigned sum = 0;
    for (size_t i = 0; i < n; ++i) { sum += b[i]; }
    if (sum & 255) { return fail(r, "bad checksum"); }
    size_t length = b[0];
    uint32_t offset = (uint32_t)b[1] << 8 | b[2];
    const uint8_t *payload = b + 4;
    switch (b[3]) {
        case 0:
            if (r->segment) {
                /* Segment addresses wrap inside their 64 KiB segment. */
                size_t first = length < 0x10000 - offset ? length : 0x10000 - offset;
                return data(context, r->base + offset, payload, first) &&
                    (first == length || data(context, r->base, payload + first, length - first));
            }
            if ((uint64_t)r->base + offset + length > 0x100000000ull) { return fail(r, "address overflow"); }
            return data(context, r->base + offset, payload, length);
        case 1:
            if (length) { return fail(r, "bad length"); }
            r->ended = true;
            return true;
        case 2:
        case 4:
            if (length != 2) { return fail(r, "bad length"); }
            r->segment = b[3] == 2;
            r->base = ((uint32_t)payload[0] << 8 | payload[1]) << (r->segment ? 4 : 16);
            return true;
        case 3:
        case 5:
            if (length != 4) { return fail(r, "bad length"); }
            r->have_start = true;
            if (b[3] == 3) {
                /* CS:IP as a linear address. */
                r->start = (((uint32_t)payload[0] << 8 | payload[1]) << 4) + ((uint32_t)payload[2] << 8 | payload[3]);
            } else {
                r->start =
                    (uint32_t)payload[0] << 24 | (uint32_t)payload[1] << 16 | (uint32_t)payload[2] << 8 | payload[3];
            }
            return true;
        default: return fail(r, "unknown record type");
    }
}

static bool srec_record(struct hr_reader *r, char type, const uint8_t *b, size_t n, hr_data data, void *context)
{
    static const unsigned widths[10] = {2, 2, 3, 4, 0, 2, 3, 4, 3, 2};
    unsigned width = widths[type - '0'];
    if (!width) { return fail(r, "unknown record type"); }
    if (n < 1 || n != (size_t)b[0] + 1) { return fail(r, "bad length"); }
    unsigned sum = 0;
    for (size_t i = 0; i < n; ++i) { sum += b[i]; }
    if ((sum & 255) != 255) { return fail(r, "bad checksum"); }
    if (b[0] < width + 1) { return fail(r, "bad length"); }
    uint32_t address = 0;
    for (unsigned i = 0; i < width; ++i) { address = address << 8 | b[1 + i]; }
    const uint8_t *payload = b + 1 + width;
    size_t length = n - 2 - width;
    switch (type) {
        case '0':
            r->header_bytes = 0;
            for (size_t i = 0; i < length && i < HR_HEADER_MAX; ++i) {
                r->header[r->header_bytes++] = (char)payload[i];
            }
            r->header[r->header_bytes] = 0;
            return true;
        case '1':
        case '2':
        case '3':
            ++r->records;
            if ((uint64_t)address + length > 0x100000000ull) { return fail(r, "address overflow"); }
            return data(context, address, payload, length);
        case '5':
        case '6': return address == r->records || fail(r, "record count mismatch");
        default:
            /* An S7, S8 or S9 end; address 0 is written when there is no entry point. */
            r->ended = true;
            r->have_start = address != 0;
            r->start = address;
            return true;
    }
}

static bool read_line(struct hr_reader *r, hr_data data, void *context)
{
    size_t length = r->used;
    r->used = 0;
    ++r->line_number;
    while (length && (r->line[length - 1] == '\r' || r->line[length - 1] == ' ' || r->line[length - 1] == '\t')) {
        --length;
    }
    if (!length) { return true; }
    char first = r->line[0];
    if (first != ':' && !(first == 'S' && length >= 2 && r->line[1] >= '0' && r->line[1] <= '9')) {
        return fail(r, "not a record");
    }
    enum hr_format format = first == ':' ? HR_IHEX : HR_SREC;
    if (r->format_known && format != r->format) { return fail(r, "mixed formats"); }
    r->format = format;
    r->format_known = true;
    if (r->ended) { return fail(r, "record after the end"); }
    size_t at = format == HR_IHEX ? 1 : 2;
    uint8_t bytes[HR_LINE_MAX / 2];
    size_t n = 0;
    for (size_t i = at; i < length; ++i) {
        if (hex_value(r->line[i]) < 0) { return fail(r, "bad hex digit"); }
    }
    if ((length - at) % 2) { return fail(r, "bad length"); }
    for (size_t i = at; i < length; i += 2) {
        bytes[n++] = (uint8_t)(hex_value(r->line[i]) << 4 | hex_value(r->line[i + 1]));
    }
    return format == HR_IHEX ? ihex_record(r, bytes, n, data, context)
                             : srec_record(r, r->line[1], bytes, n, data, context);
}

bool hr_reader_feed(struct hr_reader *r, const char *text, size_t bytes, hr_data data, void *context)
{
    if (r->error) { return false; }
    for (size_t i = 0; i < bytes; ++i) {
        if (text[i] == '\n') {
            if (!read_line(r, data, context)) { return false; }
        } else if (r->used < HR_LINE_MAX) {
            r->line[r->used++] = text[i];
        } else {
            ++r->line_number;
            return fail(r, "line too long");
        }
    }
    return true;
}

bool hr_reader_end(struct hr_reader *r, hr_data data, void *context)
{
    if (r->error || (r->used && !read_line(r, data, context))) { return false; }
    if (!r->format_known) { return fail(r, "no records"); }
    return r->format == HR_SREC || r->ended || fail(r, "no end record");
}

void hr_writer_init(struct hr_writer *w, enum hr_format format, unsigned record_bytes, unsigned width)
{
    w->format = format;
    w->width = format == HR_IHEX ? 2 : width < 2 ? 2 : width > 4 ? 4 : width;
    unsigned most = format == HR_IHEX ? 255 : 254 - w->width;
    w->record_bytes = !record_bytes ? 16 : record_bytes > most ? most : record_bytes;
    w->upper = w->address = 0;
    w->records = 0;
    w->used = 0;
}

unsigned hr_srec_width(uint64_t end) { return end <= 0x10000 ? 2 : end <= 0x1000000 ? 3 : 4; }

/* One record: the prefix, then the bytes and their checksum in hex. */
static bool record(bool ihex, char type, const uint8_t *b, size_t n, hr_write write, void *context)
{
    char line[2 + 2 * 262 + 1];
    size_t at = 0;
    unsigned sum = 0;
    line[at++] = ihex ? ':' : 'S';
    if (!ihex) { line[at++] = type; }
    for (size_t i = 0; i < n; ++i) {
        sum += b[i];
        line[at++] = hex_digits[b[i] >> 4];
        line[at++] = hex_digits[b[i] & 15];
    }
    uint8_t check = ihex ? (uint8_t)(-sum & 255) : (uint8_t)(255 - (sum & 255));
    line[at++] = hex_digits[check >> 4];
    line[at++] = hex_digits[check & 15];
    line[at++] = '\n';
    return write(context, line, at);
}
static bool ihex_line(uint8_t type, uint32_t offset, const uint8_t *data, size_t n, hr_write write, void *context)
{
    uint8_t b[4 + 255];
    b[0] = (uint8_t)n;
    b[1] = (uint8_t)(offset >> 8);
    b[2] = (uint8_t)offset;
    b[3] = type;
    for (size_t i = 0; i < n; ++i) { b[4 + i] = data[i]; }
    return record(true, 0, b, n + 4, write, context);
}
static bool
srec_line(char type, uint32_t address, unsigned width, const uint8_t *data, size_t n, hr_write write, void *context)
{
    uint8_t b[1 + 4 + 255];
    b[0] = (uint8_t)(width + n + 1);
    for (unsigned i = 0; i < width; ++i) { b[1 + i] = (uint8_t)(address >> (8 * (width - 1 - i))); }
    for (size_t i = 0; i < n; ++i) { b[1 + width + i] = data[i]; }
    return record(false, type, b, 1 + width + n, write, context);
}

static bool flush_record(struct hr_writer *w, hr_write write, void *context)
{
    if (!w->used) { return true; }
    size_t n = w->used;
    w->used = 0;
    ++w->records;
    if (w->format == HR_SREC) {
        return srec_line((char)('0' + w->width - 1), w->address, w->width, w->data, n, write, context);
    }
    if (w->address >> 16 != w->upper) {
        w->upper = w->address >> 16;
        uint8_t upper[2] = {(uint8_t)(w->upper >> 8), (uint8_t)w->upper};
        if (!ihex_line(4, 0, upper, 2, write, context)) { return false; }
    }
    return ihex_line(0, w->address & 0xFFFF, w->data, n, write, context);
}

bool hr_write_begin(struct hr_writer *w, const char *header, hr_write write, void *context)
{
    if (w->format == HR_IHEX) { return true; }
    size_t n = 0;
    while (header[n] && n < HR_HEADER_MAX) { ++n; }
    return srec_line('0', 0, 2, (const uint8_t *)header, n, write, context);
}

bool hr_write_data(
    struct hr_writer *w, uint32_t address, const uint8_t *data, size_t bytes, hr_write write, void *context)
{
    uint64_t reach = w->format == HR_IHEX ? 1ull << 32 : 1ull << (8 * w->width);
    if ((uint64_t)address + bytes > reach) { return false; }
    for (size_t i = 0; i < bytes; ++i) {
        uint32_t at = address + (uint32_t)i;
        /* A jump, or Intel HEX reaching a new 64 KiB half, starts a record. */
        if (w->used && (at != w->address + (uint32_t)w->used || (w->format == HR_IHEX && !(at & 0xFFFF))) &&
            !flush_record(w, write, context)) {
            return false;
        }
        if (!w->used) { w->address = at; }
        w->data[w->used++] = data[i];
        if (w->used == w->record_bytes && !flush_record(w, write, context)) { return false; }
    }
    return true;
}

bool hr_write_end(struct hr_writer *w, bool have_start, uint32_t start, hr_write write, void *context)
{
    if (!flush_record(w, write, context)) { return false; }
    if (w->format == HR_IHEX) {
        uint8_t entry[4] = {(uint8_t)(start >> 24), (uint8_t)(start >> 16), (uint8_t)(start >> 8), (uint8_t)start};
        return (!have_start || ihex_line(5, 0, entry, 4, write, context)) && ihex_line(1, 0, NULL, 0, write, context);
    }
    bool ok = w->records <= 0xFFFF ? srec_line('5', (uint32_t)w->records, 2, NULL, 0, write, context)
        : w->records <= 0xFFFFFF   ? srec_line('6', (uint32_t)w->records, 3, NULL, 0, write, context)
                                   : true;
    return ok && srec_line((char)('0' + 11 - w->width), start, w->width, NULL, 0, write, context);
}

void hr_image_init(struct hr_image *image, struct hr_page *pages, size_t capacity)
{
    image->pages = pages;
    image->capacity = capacity;
    image->count = image->last = 0;
    image->error = 0;
}

static struct hr_page *find_page(struct hr_image *image, uint32_t number)
{
    if (image->count && image->pages[image->last].number == number) { return &image->pages[image->last]; }
    for (size_t i = 0; i < image->count; ++i) {
        if (image->pages[i].number == number) {
            image->last = i;
            return &image->pages[i];
        }
    }
    if (image->count == image->capacity) { return NULL; }
    struct hr_page *page = &image->pages[image->count];
    page->number = number;
    for (size_t i = 0; i < sizeof(page->set); ++i) { page->set[i] = 0; }
    image->last = image->count++;
    return page;
}

bool hr_image_put(void *context, uint32_t address, const uint8_t *data, size_t bytes)
{
    struct hr_image *image = context;
    for (size_t i = 0; i < bytes; ++i) {
        uint32_t at = address + (uint32_t)i;
        struct hr_page *page = find_page(image, at / HR_PAGE);
        if (!page) {
            image->error = "image full";
            return false;
        }
        unsigned offset = at % HR_PAGE;
        uint8_t bit = (uint8_t)(1u << (offset & 7));
        if (page->set[offset / 8] & bit) {
            if (page->data[offset] != data[i]) {
                image->error = "data given twice differs";
                return false;
            }
            continue;
        }
        page->set[offset / 8] |= bit;
        page->data[offset] = data[i];
    }
    return true;
}

/* The page after the one numbered after (or the first with none). */
static const struct hr_page *next_page(const struct hr_image *image, const struct hr_page *after)
{
    const struct hr_page *best = NULL;
    for (size_t i = 0; i < image->count; ++i) {
        const struct hr_page *page = &image->pages[i];
        if ((!after || page->number > after->number) && (!best || page->number < best->number)) { best = page; }
    }
    return best;
}
static bool is_set(const struct hr_page *page, unsigned offset) { return page->set[offset / 8] >> (offset & 7) & 1; }

bool hr_image_range(const struct hr_image *image, uint32_t *low, uint64_t *end)
{
    const struct hr_page *first = next_page(image, NULL), *last = first;
    if (!first) { return false; }
    for (const struct hr_page *page = first; page; page = next_page(image, page)) { last = page; }
    unsigned at = 0, top = HR_PAGE;
    while (!is_set(first, at)) { ++at; }
    while (!is_set(last, top - 1)) { --top; }
    *low = first->number * HR_PAGE + at;
    *end = (uint64_t)last->number * HR_PAGE + top;
    return true;
}

typedef bool (*run_fn)(void *context, uint32_t address, const uint8_t *data, size_t bytes);
static bool each_run(const struct hr_image *image, run_fn run, void *context)
{
    for (const struct hr_page *page = next_page(image, NULL); page; page = next_page(image, page)) {
        for (unsigned at = 0; at < HR_PAGE;) {
            if (!is_set(page, at)) {
                ++at;
                continue;
            }
            unsigned end = at;
            while (end < HR_PAGE && is_set(page, end)) { ++end; }
            if (!run(context, page->number * HR_PAGE + at, page->data + at, end - at)) { return false; }
            at = end;
        }
    }
    return true;
}

struct emit_state {
    struct hr_writer *writer;
    hr_write write;
    void *context;
    uint64_t next;
    uint8_t fill;
};
static bool emit_run(void *context, uint32_t address, const uint8_t *data, size_t bytes)
{
    struct emit_state *s = context;
    return hr_write_data(s->writer, address, data, bytes, s->write, s->context);
}
bool hr_image_emit(const struct hr_image *image, struct hr_writer *writer, hr_write write, void *context)
{
    struct emit_state s = {writer, write, context, 0, 0};
    return each_run(image, emit_run, &s);
}

static bool binary_run(void *context, uint32_t address, const uint8_t *data, size_t bytes)
{
    struct emit_state *s = context;
    char gap[256];
    for (size_t i = 0; i < sizeof(gap); ++i) { gap[i] = (char)s->fill; }
    while (s->next < address) {
        uint64_t n = address - s->next < sizeof(gap) ? address - s->next : sizeof(gap);
        if (!s->write(s->context, gap, (size_t)n)) { return false; }
        s->next += n;
    }
    s->next = (uint64_t)address + bytes;
    return s->write(s->context, (const char *)data, bytes);
}
bool hr_image_binary(const struct hr_image *image, uint8_t fill, hr_write write, void *context)
{
    uint32_t low;
    uint64_t end;
    if (!hr_image_range(image, &low, &end)) { return true; }
    struct emit_state s = {NULL, write, context, low, fill};
    return each_run(image, binary_run, &s);
}
