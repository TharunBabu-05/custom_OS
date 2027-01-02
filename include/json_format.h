#ifndef OUROS_JSON_FORMAT_H
#define OUROS_JSON_FORMAT_H
/* jfmt (task 692): JSON read as Python's json.loads reads it and written as
 * json.dumps writes it, indented, compact or with sorted keys.
 *
 * Reading follows CPython's C scanner: the same error messages at the same
 * positions (line, column and character offset, all in code points), the
 * same number grammar (a prefix match, so "01" is 0 followed by extra data)
 * and the same string escapes, with \u surrogate pairs joined. It is strict
 * RFC 8259: NaN and Infinity are refused. A duplicate key keeps its first
 * position and its last value, as a Python dict does.
 *
 * Writing follows json.dumps: integers are copied ("-0" becomes "0") and
 * other numbers are printed as Python's repr of the nearest binary64 value,
 * computed exactly with big integers, so "1e5" is "100000.0" and "1e400" is
 * "Infinity". Strings are escaped as ensure_ascii does, or only as needed. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { JF_DEPTH = 256, JF_FLOAT_BYTES = 32 };
#define JF_NONE UINT32_MAX
enum jf_type { JF_NULL, JF_TRUE, JF_FALSE, JF_INTEGER, JF_FLOAT, JF_STRING, JF_ARRAY, JF_OBJECT };
enum jf_status { JF_OK, JF_INVALID, JF_FULL };

struct jf_node {
    uint32_t text, bytes; /* numbers: in the input; strings: decoded, in the text arena */
    uint32_t key, key_bytes; /* object members: the decoded key, in the text arena */
    uint32_t first, next; /* children of arrays and objects; JF_NONE ends a list */
    uint32_t order; /* position among the members of its object */
    uint8_t type;
};

struct jf_error {
    const char *message; /* Python's wording, such as "Expecting value" */
    size_t offset; /* in code points, as Python's JSONDecodeError.pos */
    unsigned long line, column;
};

/* The caller supplies the arenas. A text arena as large as the input, and
 * bytes / 2 + 2 nodes, always suffice. */
struct jf_doc {
    struct jf_node *nodes;
    uint32_t capacity, count;
    char *text;
    size_t text_capacity, text_used;
    const char *input;
    size_t bytes;
    struct jf_error error;
    struct {
        uint32_t node, tail, key, key_bytes, members;
    } stack[JF_DEPTH];
};

struct jf_style {
    int indent; /* spaces per level; below 0 writes compact JSON */
    bool tab; /* indent with one tab per level instead */
    bool sort_keys; /* json.dumps(sort_keys=True) */
    bool ascii; /* ensure_ascii: escape every byte outside printable ASCII */
};
typedef bool (*jf_write_fn)(void *context, const char *data, size_t bytes);

void jf_init(struct jf_doc *, struct jf_node *nodes, uint32_t capacity, char *text, size_t text_capacity);
/* Reads one document. The input must stay in place until it is written.
 * On JF_INVALID or JF_FULL the error is set; the root is node 0. */
enum jf_status jf_parse(struct jf_doc *, const char *json, size_t bytes);
/* Writes the document and a final newline, as python -m json.tool does.
 * Sorting keys reorders the document's members in place. */
bool jf_write(struct jf_doc *, const struct jf_style *, jf_write_fn, void *context);
/* Python's repr of the binary64 value nearest a JSON number with a fraction
 * or an exponent, or "Infinity" and "-Infinity". out holds JF_FLOAT_BYTES;
 * returns the length. */
size_t jf_float(const char *number, size_t bytes, char *out);
#endif
