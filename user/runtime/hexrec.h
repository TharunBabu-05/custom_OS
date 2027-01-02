#ifndef OUROS_HEXREC_H
#define OUROS_HEXREC_H
/* uihex (task 699): Intel HEX and Motorola S-records, read, written and
 * laid out as an image with gaps. Independent of files so host tests can
 * drive it. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef bool (*hr_write)(void *context, const char *data, size_t bytes);
typedef bool (*hr_data)(void *context, uint32_t address, const uint8_t *data, size_t bytes);
enum hr_format { HR_IHEX, HR_SREC };
enum { HR_LINE_MAX = 528, HR_HEADER_MAX = 64, HR_PAGE = 4096 };

/* Reader: each line is a record, ":" for Intel HEX or "S" for S-records
 * (one format per file). Checksums, lengths and record types are checked;
 * Intel HEX types 02 and 04 set the upper address and 03 and 05 the start,
 * and an S5 or S6 count must match the data records before it; an S7, S8
 * or S9 end gives the start, unless it is 0. Data goes to
 * the callback with its full 32-bit address. */
struct hr_reader {
    enum hr_format format;
    bool format_known, ended, have_start, segment;
    uint32_t base, start;
    unsigned long line_number, records;
    const char *error; /* why reading stopped, or NULL */
    size_t used, header_bytes;
    char header[HR_HEADER_MAX + 1]; /* the S0 text */
    char line[HR_LINE_MAX + 1];
};
void hr_reader_init(struct hr_reader *);
bool hr_reader_feed(struct hr_reader *, const char *text, size_t bytes, hr_data, void *context);
/* Reads a last line without a newline; Intel HEX needs its end record. */
bool hr_reader_end(struct hr_reader *, hr_data, void *context);

/* Writer: data is gathered into records of record_bytes, so the layout
 * does not depend on how the data is handed over. Intel HEX records stay
 * inside 64 KiB and a type 04 record comes before each new upper half;
 * S-records have width address bytes (2 S1, 3 S2, 4 S3), an S0 header, an
 * S5 or S6 count and an S9, S8 or S7 end. Hex digits are upper case. */
struct hr_writer {
    enum hr_format format;
    unsigned record_bytes, width;
    uint32_t upper, address;
    unsigned long records;
    size_t used;
    uint8_t data[255];
};
/* record_bytes 0 means 16; both are clamped to what the format allows. */
void hr_writer_init(struct hr_writer *, enum hr_format, unsigned record_bytes, unsigned width);
/* The S-record address width for data that ends before end. */
unsigned hr_srec_width(uint64_t end);
bool hr_write_begin(struct hr_writer *, const char *header, hr_write, void *context);
/* False for data past what the address width reaches. */
bool hr_write_data(struct hr_writer *, uint32_t address, const uint8_t *data, size_t bytes, hr_write, void *context);
bool hr_write_end(struct hr_writer *, bool have_start, uint32_t start, hr_write, void *context);

/* Image: 4 KiB pages from the caller, in any order, each with a map of the
 * bytes that were given. A byte given twice must have the same value. */
struct hr_page {
    uint32_t number;
    uint8_t set[HR_PAGE / 8];
    uint8_t data[HR_PAGE];
};
struct hr_image {
    struct hr_page *pages;
    size_t capacity, count, last;
    const char *error;
};
void hr_image_init(struct hr_image *, struct hr_page *pages, size_t capacity);
/* An hr_data callback: context is the image. */
bool hr_image_put(void *image, uint32_t address, const uint8_t *data, size_t bytes);
/* The first address given and one past the last; false when empty. */
bool hr_image_range(const struct hr_image *, uint32_t *low, uint64_t *end);
/* The bytes given, in address order, to a writer (gaps stay gaps). */
bool hr_image_emit(const struct hr_image *, struct hr_writer *, hr_write, void *context);
/* The bytes from the lowest to the highest, with fill in the gaps. */
bool hr_image_binary(const struct hr_image *, uint8_t fill, hr_write, void *context);
#endif
