#ifndef OUROS_UUCODE_H
#define OUROS_UUCODE_H
/* uuencode and uudecode (task 697): the POSIX formats, traditional
 * ("begin MODE NAME", 45-byte lines, "`" and "end") and base64
 * ("begin-base64 MODE NAME", 45-byte lines, "===="). Independent of files
 * so host tests can drive them. */
#include <stdbool.h>
#include <stddef.h>

typedef bool (*uu_write)(void *context, const char *data, size_t bytes);
enum { UU_LINE_BYTES = 45, UU_NAME_MAX = 255, UU_TEXT_MAX = 512 };

struct uu_encoder {
    bool base64;
    unsigned char line[UU_LINE_BYTES];
    size_t used;
};
/* Writes the begin line; mode is printed in octal. */
bool uu_encode_begin(struct uu_encoder *, bool base64, unsigned mode, const char *name, uu_write, void *context);
bool uu_encode_feed(struct uu_encoder *, const unsigned char *data, size_t bytes, uu_write, void *context);
/* Writes the last short line and the end lines. */
bool uu_encode_end(struct uu_encoder *, uu_write, void *context);

/* Decoding skips text before a begin line and decodes every encoded file
 * in the input. begin is called with each file's name and mode before its
 * data; write gets the decoded bytes. Lines of the traditional form may
 * use space or "`" for zero and may have lost trailing spaces. */
typedef bool (*uu_begin)(void *context, const char *name, unsigned mode);
struct uu_decoder {
    enum { UU_SEARCH, UU_BODY, UU_BASE64 } state;
    bool skipping; /* an overlong line outside a body is being skipped */
    unsigned files, mode;
    unsigned long line_number;
    const char *error; /* why decoding stopped, or NULL */
    unsigned bits, value;
    size_t used;
    char line[UU_TEXT_MAX + 1], name[UU_NAME_MAX + 1];
};
void uu_decode_init(struct uu_decoder *);
/* False when a callback fails or the input is malformed (error is set). */
bool uu_decode_feed(struct uu_decoder *, const char *text, size_t bytes, uu_begin, uu_write, void *context);
/* Finishes a last line without a newline; false, with error set, when no
 * file was found or the last one has no end line. */
bool uu_decode_end(struct uu_decoder *, uu_begin, uu_write, void *context);
#endif
