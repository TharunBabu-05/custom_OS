#ifndef OUROS_CHARCONV_H
#define OUROS_CHARCONV_H
/* The iconv engine (task 665): UTF-8, UTF-16LE/BE, UTF-32LE/BE,
 * ISO-8859-1 and ASCII, streaming, with strict decoding (no overlong
 * UTF-8, surrogates or code points past U+10FFFF). */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum cc_encoding { CC_UTF8, CC_UTF16LE, CC_UTF16BE, CC_UTF32LE, CC_UTF32BE, CC_LATIN1, CC_ASCII, CC_NONE };
/* Finds an encoding by name, ignoring case: UTF-8, UTF8, UTF-16LE,
 * UTF-16BE, UTF-32LE, UTF-32BE, ISO-8859-1, LATIN1, ASCII, US-ASCII. */
enum cc_encoding cc_find(const char *name);

typedef bool (*cc_write)(void *context, const void *data, size_t bytes);
enum { CC_OK, CC_INVALID, CC_UNENCODABLE, CC_WRITE };
struct cc_state {
    enum cc_encoding from, to;
    bool skip; /* -c: drop invalid input and characters the target lacks */
    unsigned char pending[8];
    size_t pending_bytes;
    uint64_t offset; /* input bytes consumed */
};
void cc_init(struct cc_state *, enum cc_encoding from, enum cc_encoding to, bool skip);
/* Returns CC_OK, or the error with state->offset at the offending byte. */
int cc_convert(struct cc_state *, const unsigned char *data, size_t bytes, cc_write, void *context);
/* CC_INVALID when input ends inside a character (unless skipping). */
int cc_finish(struct cc_state *);
#endif
