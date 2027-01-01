/* file and strings engines (task 664); see filetype.h. Self-contained. */
#include "filetype.h"

struct text {
    char *out;
    size_t used, capacity;
};

static void add(struct text *t, const char *s)
{
    while (*s && t->used + 1 < t->capacity) { t->out[t->used++] = *s++; }
    t->out[t->used] = 0;
}

static void add_number(struct text *t, uint64_t value)
{
    char digits[24];
    size_t n = 0;
    do {
        digits[n++] = (char)('0' + value % 10);
        value /= 10;
    } while (value);
    char s[24];
    for (size_t i = 0; i < n; ++i) { s[i] = digits[n - 1 - i]; }
    s[n] = 0;
    add(t, s);
}

static bool starts(const unsigned char *d, size_t n, const char *magic, size_t length, size_t at)
{
    if (at + length > n) { return false; }
    for (size_t i = 0; i < length; ++i) {
        if (d[at + i] != (unsigned char)magic[i]) { return false; }
    }
    return true;
}

static uint32_t le16(const unsigned char *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8; }
static uint32_t le32(const unsigned char *p) { return le16(p) | le16(p + 2) << 16; }
static uint32_t be32(const unsigned char *p)
{ return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

static void elf(struct text *t, const unsigned char *d, size_t n)
{
    add(t, "ELF ");
    add(t, d[4] == 2 ? "64-bit " : d[4] == 1 ? "32-bit " : "invalid class ");
    bool big = d[5] == 2;
    add(t, big ? "MSB " : "LSB ");
    if (n < 20) {
        add(t, "(truncated)");
        return;
    }
    uint32_t type = big ? (uint32_t)d[16] << 8 | d[17] : le16(d + 16);
    uint32_t machine = big ? (uint32_t)d[18] << 8 | d[19] : le16(d + 18);
    add(t,
        type == 1       ? "relocatable"
            : type == 2 ? "executable"
            : type == 3 ? "shared object"
            : type == 4 ? "core file"
                        : "unknown type");
    add(t,
        machine == 0xb7       ? ", ARM aarch64"
            : machine == 0x3e ? ", x86-64"
            : machine == 0xf3 ? ", UCB RISC-V"
            : machine == 0x28 ? ", ARM"
            : machine == 0x03 ? ", Intel 80386"
                              : ", unknown machine");
}

/* Text: ASCII, UTF-8 or data, with the line terminators noted. */
static void text_kind(struct text *t, const unsigned char *d, size_t n)
{
    bool ascii = true, crlf = false;
    for (size_t i = 0; i < n;) {
        unsigned c = d[i];
        if (c < 0x80) {
            bool control =
                (c < 0x20 && c != '\n' && c != '\r' && c != '\t' && c != '\f' && c != '\b' && c != 27) || c == 0x7f;
            if (control) {
                add(t, "data");
                return;
            }
            crlf = crlf || (c == '\r' && i + 1 < n && d[i + 1] == '\n');
            ++i;
            continue;
        }
        size_t length = c >= 0xf0 && c <= 0xf4 ? 4 : c >= 0xe0 ? 3 : c >= 0xc2 && c < 0xe0 ? 2 : 0;
        if (!length || (c >= 0xf5)) {
            add(t, "data");
            return;
        }
        if (i + length > n) { break; } /* a character cut by the probe */
        for (size_t k = 1; k < length; ++k) {
            if ((d[i + k] & 0xc0) != 0x80) {
                add(t, "data");
                return;
            }
        }
        ascii = false;
        i += length;
    }
    if (n >= 2 && d[0] == '#' && d[1] == '!') {
        size_t i = 2;
        while (i < n && d[i] == ' ') { ++i; }
        size_t end = i;
        while (end < n && d[end] != '\n' && d[end] != ' ') { ++end; }
        char program[64];
        size_t k = 0;
        for (size_t j = i; j < end && k + 1 < sizeof(program); ++j) { program[k++] = (char)d[j]; }
        program[k] = 0;
        add(t, "a ");
        add(t, program);
        add(t, " script, ");
    }
    add(t, ascii ? "ASCII text" : "UTF-8 Unicode text");
    if (crlf) { add(t, ", with CRLF line terminators"); }
}

void ft_identify(const unsigned char *d, size_t n, char *out, size_t capacity)
{
    struct text t = {out, 0, capacity};
    if (capacity) { out[0] = 0; }
    if (!n) {
        add(&t, "empty");
    } else if (starts(d, n, "\177ELF", 4, 0) && n >= 6) {
        elf(&t, d, n);
    } else if (starts(d, n, "\211PNG\r\n\032\n", 8, 0)) {
        add(&t, "PNG image data");
        if (n >= 24 && starts(d, n, "IHDR", 4, 12)) {
            add(&t, ", ");
            add_number(&t, be32(d + 16));
            add(&t, " x ");
            add_number(&t, be32(d + 20));
        }
    } else if (starts(d, n, "\377\330\377", 3, 0)) {
        add(&t, "JPEG image data");
    } else if (starts(d, n, "GIF87a", 6, 0) || starts(d, n, "GIF89a", 6, 0)) {
        add(&t, d[4] == '9' ? "GIF image data, version 89a" : "GIF image data, version 87a");
        if (n >= 10) {
            add(&t, ", ");
            add_number(&t, le16(d + 6));
            add(&t, " x ");
            add_number(&t, le16(d + 8));
        }
    } else if (starts(d, n, "BM", 2, 0) && n >= 30 && le32(d + 14) >= 12) {
        add(&t, "PC bitmap, ");
        add_number(&t, le32(d + 18));
        add(&t, " x ");
        add_number(&t, le32(d + 22));
        add(&t, " x ");
        add_number(&t, le16(d + 28));
    } else if (starts(d, n, "\037\213", 2, 0)) {
        add(&t, "gzip compressed data");
    } else if (starts(d, n, "PK\003\004", 4, 0) || starts(d, n, "PK\005\006", 4, 0)) {
        add(&t, "Zip archive data");
    } else if (starts(d, n, "ustar", 5, 257)) {
        add(&t, "POSIX tar archive");
    } else if (starts(d, n, "%PDF-", 5, 0)) {
        add(&t, "PDF document, version ");
        char version[8];
        size_t k = 0;
        for (size_t i = 5; i < n && k + 1 < sizeof(version) && ((d[i] >= '0' && d[i] <= '9') || d[i] == '.'); ++i) {
            version[k++] = (char)d[i];
        }
        version[k] = 0;
        add(&t, version);
    } else if (starts(d, n, "RIFF", 4, 0) && starts(d, n, "WAVE", 4, 8)) {
        add(&t, "RIFF (little-endian) data, WAVE audio");
    } else if (starts(d, n, "\3757zXZ\0", 6, 0)) {
        add(&t, "XZ compressed data");
    } else if (starts(d, n, "BZh", 3, 0) && n > 3 && d[3] >= '1' && d[3] <= '9') {
        add(&t, "bzip2 compressed data, block size = ");
        add_number(&t, (uint64_t)(d[3] - '0') * 100);
        add(&t, "k");
    } else if (starts(d, n, "\050\265\057\375", 4, 0)) {
        add(&t, "Zstandard compressed data");
    } else if (starts(d, n, "7z\274\257\047\034", 6, 0)) {
        add(&t, "7-zip archive data");
    } else if (starts(d, n, "\0asm", 4, 0)) {
        add(&t, "WebAssembly (wasm) binary module");
    } else if (starts(d, n, "!<arch>\n", 8, 0)) {
        add(&t, "current ar archive");
    } else if (starts(d, n, "070701", 6, 0)) {
        add(&t, "ASCII cpio archive (SVR4 with no CRC)");
    } else if (starts(d, n, "\320\015\376\355", 4, 0)) {
        add(&t, "Device Tree Blob");
    } else if (starts(d, n, "SQLite format 3", 16, 0)) {
        add(&t, "SQLite 3.x database");
    } else if (starts(d, n, "OUROSRP", 7, 0) && n > 7) {
        add(&t, "OurOS package, format ");
        char v[2] = {(char)d[7], 0};
        add(&t, v);
    } else if (starts(d, n, "OUROSIX", 7, 0)) {
        add(&t, "OurOS package index");
    } else if (starts(d, n, "MZ", 2, 0)) {
        add(&t, "MS-DOS executable");
    } else if (starts(d, n, "\377\376", 2, 0) || starts(d, n, "\376\377", 2, 0)) {
        add(&t, d[0] == 0xff ? "Unicode text, UTF-16, little-endian" : "Unicode text, UTF-16, big-endian");
    } else if (n >= 512 && d[510] == 0x55 && d[511] == 0xaa) {
        add(&t, "DOS/MBR boot sector");
    } else {
        text_kind(&t, d, n);
    }
}

/* strings ---------------------------------------------------------------- */

void ft_strings_init(struct ft_strings *s, unsigned min, char radix)
{
    *s = (struct ft_strings){.min = min ? min : 1, .radix = radix};
    if (s->min > sizeof(s->pending)) { s->min = sizeof(s->pending); }
}

static bool write_offset(const struct ft_strings *s, ft_write write, void *context)
{
    if (!s->radix) { return true; }
    unsigned base = s->radix == 'x' ? 16 : s->radix == 'o' ? 8 : 10;
    char digits[24];
    size_t n = 0;
    uint64_t v = s->start;
    do {
        digits[n++] = "0123456789abcdef"[v % base];
        v /= base;
    } while (v);
    char field[32];
    size_t used = 0;
    for (size_t pad = n; pad < 7; ++pad) { field[used++] = ' '; }
    while (n) { field[used++] = digits[--n]; }
    field[used++] = ' ';
    return write(context, field, used);
}

static bool finish_run(struct ft_strings *s, ft_write write, void *context)
{
    bool ok = s->length < s->min || write(context, "\n", 1);
    s->length = 0;
    return ok;
}

bool ft_strings_feed(struct ft_strings *s, const unsigned char *data, size_t bytes, ft_write write, void *context)
{
    for (size_t i = 0; i < bytes; ++i, ++s->offset) {
        unsigned char c = data[i];
        bool printable = (c >= ' ' && c < 127) || c == '\t';
        if (!printable) {
            if (!finish_run(s, write, context)) { return false; }
            continue;
        }
        if (!s->length) { s->start = s->offset; }
        if (s->length < s->min) {
            s->pending[s->length++] = (char)c;
            if (s->length == s->min && (!write_offset(s, write, context) || !write(context, s->pending, s->length))) {
                return false;
            }
            continue;
        }
        ++s->length;
        if (!write(context, (const char *)&c, 1)) { return false; }
    }
    return true;
}

bool ft_strings_end(struct ft_strings *s, ft_write write, void *context) { return finish_run(s, write, context); }
