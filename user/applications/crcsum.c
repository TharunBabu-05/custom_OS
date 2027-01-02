/* crcsum [-a NAME | -m WIDTH,POLY,INIT,REFIN,REFOUT,XOROUT] [FILE...]
 * crcsum -l | -t  (task 700)
 * Prints "HEX  NAME" CRCs of files (standard input by default) with a CRC
 * catalogue variant (CRC-32/ISO-HDLC by default) or a Rocksoft model of
 * width 1 to 64. -l lists the variants with their parameters, and -t checks
 * each against its catalogue check value for "123456789". */
#include "app_args.h"
#include "crc_model.h"
#include "file_input.h"
#include "libc.h"
#include "text_io.h"

static int usage(void)
{
    uos_puts(
        "Usage: crcsum [-a NAME | -m WIDTH,POLY,INIT,REFIN,REFOUT,XOROUT] [FILE...]\n"
        "       crcsum -l | -t\n");
    return 2;
}

static bool write_hex(uint64_t value, unsigned width)
{
    char hex[16];
    unsigned digits = (width + 3) / 4;
    for (unsigned i = digits; i--; value >>= 4) { hex[i] = "0123456789abcdef"[value & 15]; }
    return text_write(hex, digits);
}

static bool line(const char *label, uint64_t value, unsigned width)
{ return text_write(label, strlen(label)) && text_write("0x", 2) && write_hex(value, width); }

static int list(void)
{
    for (size_t i = 0; i < crc_model_count(); ++i) {
        const struct crc_model *m = crc_model_at(i);
        char head[64];
        snprintf(head, sizeof(head), "%s width=%u", m->name, m->width);
        if (!text_write(head, strlen(head)) || !line(" poly=", m->poly, m->width) ||
            !line(" init=", m->init, m->width) ||
            !text_write(m->refin ? " refin=true" : " refin=false", m->refin ? 11 : 12) ||
            !text_write(m->refout ? " refout=true" : " refout=false", m->refout ? 12 : 13) ||
            !line(" xorout=", m->xorout, m->width) || !line(" check=", m->check, m->width) || !text_write("\n", 1)) {
            return 1;
        }
    }
    return 0;
}

static int self_test(void)
{
    unsigned bad = 0;
    for (size_t i = 0; i < crc_model_count(); ++i) {
        const struct crc_model *m = crc_model_at(i);
        struct crc c;
        bool ok = crc_init(&c, m);
        crc_update(&c, "123456789", 9);
        ok = ok && crc_final(&c) == m->check;
        bad += !ok;
        printf("%s: %s\n", m->name, ok ? "OK" : "FAILED");
    }
    if (bad) {
        printf("crcsum: %u of %u variants failed\n", bad, (unsigned)crc_model_count());
        return 1;
    }
    printf("crcsum: all %u variants give their check values\n", (unsigned)crc_model_count());
    return 0;
}

static bool sum(const char *path, const struct crc_model *m, uint64_t *out)
{
    int64_t input = file_input_open(path);
    if (input < 0) { return false; }
    struct crc c;
    crc_init(&c, m);
    unsigned char chunk[TEXT_IO_BYTES];
    for (int64_t n; (n = file_input_read(input, chunk, sizeof(chunk))) != 0;) {
        if (n < 0) { return file_input_finish(input, 1) && false; }
        crc_update(&c, chunk, (size_t)n);
    }
    *out = crc_final(&c);
    return !file_input_finish(input, 0);
}

int app_main(void)
{
    int64_t argc = uos_argc();
    unsigned at = 1;
    char arg[APP_ARG_BYTES];
    static struct crc_model custom;
    const struct crc_model *model = crc_model_find("CRC-32/ISO-HDLC");
    for (; at < argc; ++at) {
        if (uos_arg(at, arg, sizeof(arg)) < 2 || arg[0] != '-') { break; }
        if (!strcmp(arg, "-l") && argc == 2) { return list(); }
        if (!strcmp(arg, "-t") && argc == 2) { return self_test(); }
        if (!strcmp(arg, "-a") && at + 1 < argc && uos_arg(++at, arg, sizeof(arg)) > 0) {
            if (!(model = crc_model_find(arg))) {
                printf("crcsum: unknown CRC %s (crcsum -l lists them)\n", arg);
                return 2;
            }
        } else if (!strcmp(arg, "-m") && at + 1 < argc && uos_arg(++at, arg, sizeof(arg)) > 0) {
            if (!crc_model_parse(arg, strlen(arg), &custom)) {
                uos_puts("crcsum: -m needs WIDTH,POLY,INIT,REFIN,REFOUT,XOROUT with width 1-64\n");
                return 2;
            }
            model = &custom;
        } else {
            return usage();
        }
    }
    int result = 0;
    for (unsigned i = at < argc ? at : 0; i < (at < argc ? (unsigned)argc : 1u); ++i) {
        if (i && uos_arg(i, arg, sizeof(arg)) <= 0) { return 2; }
        const char *name = i ? arg : "-";
        uint64_t value;
        if (!sum(name, model, &value)) {
            printf("crcsum: %s: cannot read\n", name);
            result = 1;
        } else if (!write_hex(value, model->width) || !text_write("  ", 2) || !text_write(name, strlen(name)) ||
                   !text_write("\n", 1)) {
            return 1;
        }
    }
    return result;
}
