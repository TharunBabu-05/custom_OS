/* qprint (task 698): RFC 2045 quoted-printable, as binascii.b2a_qp and
 * a2b_qp do it (the functions behind Python's quopri). */
#include "qprint.h"

static const char hex_digits[] = "0123456789ABCDEF";

static bool flush(char *out, size_t *used, qp_write write, void *context)
{
    size_t n = *used;
    *used = 0;
    return !n || write(context, out, n);
}
static bool put(struct qp_encoder *e, const char *data, size_t bytes, qp_write write, void *context)
{
    for (size_t i = 0; i < bytes; ++i) {
        if (e->out_used == QP_OUT && !flush(e->out, &e->out_used, write, context)) { return false; }
        e->out[e->out_used++] = data[i];
    }
    return true;
}
/* Writes a held literal space or tab: something other than a line end follows it. */
static bool release(struct qp_encoder *e, qp_write write, void *context)
{
    char held = e->held;
    e->held = 0;
    return !held || put(e, &held, 1, write, context);
}
static bool put_escape(struct qp_encoder *e, unsigned char c, qp_write write, void *context)
{
    char escape[3] = {'=', hex_digits[c >> 4], hex_digits[c & 15]};
    return put(e, escape, 3, write, context);
}
static bool line_end(struct qp_encoder *e, bool soft, qp_write write, void *context)
{
    return (!soft || put(e, "=", 1, write, context)) &&
        (e->crlf ? put(e, "\r\n", 2, write, context) : put(e, "\n", 1, write, context));
}

void qp_encode_init(struct qp_encoder *e, bool quotetabs, bool binary, bool header)
{
    e->quotetabs = quotetabs;
    e->binary = binary;
    e->header = header;
    e->decided = e->crlf = e->pending_set = false;
    e->pending = 0;
    e->held = 0;
    e->column = 0;
    e->probed = e->out_used = 0;
}

/* One byte c, with the byte after it when there is one; returns how many
 * bytes it used (2 for CRLF) or 0 when the output failed. */
static unsigned
encode_byte(struct qp_encoder *e, unsigned char c, bool more, unsigned char next, qp_write write, void *context)
{
    bool text = !e->binary;
    bool escape = c > 126 || c == '=' || (e->header && c == '_') ||
        (c == '.' && !e->column && (!more || next == '\n' || next == '\r' || !next)) ||
        (!text && (c == '\r' || c == '\n')) || ((c == '\t' || c == ' ') && !more) ||
        (c < 33 && c != '\r' && c != '\n' && (e->quotetabs || (c != '\t' && c != ' ')));
    if (escape) {
        if (!release(e, write, context)) { return 0; }
        if (e->column + 3 >= QP_LINE) {
            if (!line_end(e, true, write, context)) { return 0; }
            e->column = 0;
        }
        e->column += 3;
        return put_escape(e, c, write, context);
    }
    if (text && (c == '\n' || (more && c == '\r' && next == '\n'))) {
        /* A space or tab before a line end is encoded, whatever the column. */
        char held = e->held;
        e->held = 0;
        if (held && !put_escape(e, (unsigned char)held, write, context)) { return 0; }
        e->column = 0;
        return line_end(e, false, write, context) ? (c == '\r' ? 2 : 1) : 0;
    }
    if (!release(e, write, context)) { return 0; }
    if (more && next != '\n' && e->column + 1 >= QP_LINE) {
        if (!line_end(e, true, write, context)) { return 0; }
        e->column = 0;
    }
    ++e->column;
    if (e->header && c == ' ') { return put(e, "_", 1, write, context); }
    if (c == ' ' || c == '\t') {
        e->held = (char)c;
        return 1;
    }
    return put(e, (const char *)&c, 1, write, context);
}

static bool encode_bytes(struct qp_encoder *e, const unsigned char *data, size_t bytes, qp_write write, void *context)
{
    for (size_t i = 0; i < bytes; ++i) {
        if (!e->pending_set) {
            e->pending = data[i];
            e->pending_set = true;
            continue;
        }
        unsigned used = encode_byte(e, e->pending, true, data[i], write, context);
        if (!used) { return false; }
        e->pending_set = used == 1;
        e->pending = data[i];
    }
    return true;
}

/* Line ends follow the first LF of the input: CRLF when a CR is before it. */
static bool decide(struct qp_encoder *e, qp_write write, void *context)
{
    e->decided = true;
    for (size_t i = 0; i < e->probed; ++i) {
        if (e->probe[i] == '\n') {
            e->crlf = i && e->probe[i - 1] == '\r';
            break;
        }
    }
    return encode_bytes(e, e->probe, e->probed, write, context);
}

bool qp_encode_feed(struct qp_encoder *e, const unsigned char *data, size_t bytes, qp_write write, void *context)
{
    while (!e->decided && bytes) {
        unsigned char c = *data++;
        --bytes;
        e->probe[e->probed++] = c;
        if ((c == '\n' || e->probed == QP_PROBE) && !decide(e, write, context)) { return false; }
    }
    return encode_bytes(e, data, bytes, write, context) && flush(e->out, &e->out_used, write, context);
}

bool qp_encode_end(struct qp_encoder *e, qp_write write, void *context)
{
    if (!e->decided && !decide(e, write, context)) { return false; }
    if (e->pending_set) {
        e->pending_set = false;
        if (!encode_byte(e, e->pending, false, 0, write, context)) { return false; }
    }
    return release(e, write, context) && flush(e->out, &e->out_used, write, context);
}

enum { QP_NORMAL, QP_EQUALS, QP_HEX, QP_SKIP };

void qp_decode_init(struct qp_decoder *d, bool header)
{
    d->header = header;
    d->state = QP_NORMAL;
    d->first = 0;
    d->out_used = 0;
}
static bool emit(struct qp_decoder *d, char c, qp_write write, void *context)
{
    if (d->out_used == QP_OUT && !flush(d->out, &d->out_used, write, context)) { return false; }
    d->out[d->out_used++] = c;
    return true;
}
static int hex_value(char c)
{
    if (c >= '0' && c <= '9') { return c - '0'; }
    if (c >= 'A' && c <= 'F') { return c - 'A' + 10; }
    if (c >= 'a' && c <= 'f') { return c - 'a' + 10; }
    return -1;
}
static bool plain(struct qp_decoder *d, char c, qp_write write, void *context)
{
    if (c == '=') {
        d->state = QP_EQUALS;
        return true;
    }
    return emit(d, d->header && c == '_' ? ' ' : c, write, context);
}

bool qp_decode_feed(struct qp_decoder *d, const char *text, size_t bytes, qp_write write, void *context)
{
    for (size_t i = 0; i < bytes; ++i) {
        char c = text[i];
        bool ok = true;
        switch (d->state) {
            case QP_NORMAL: ok = plain(d, c, write, context); break;
            case QP_EQUALS:
                d->state = QP_NORMAL;
                if (c == '\n') {
                    /* A soft line break. */
                } else if (c == '\r') {
                    d->state = QP_SKIP; /* up to and with the LF */
                } else if (c == '=') {
                    ok = emit(d, '=', write, context);
                } else if (hex_value(c) >= 0) {
                    d->state = QP_HEX;
                    d->first = c;
                } else {
                    ok = emit(d, '=', write, context) && plain(d, c, write, context);
                }
                break;
            case QP_HEX:
                d->state = QP_NORMAL;
                if (hex_value(c) >= 0) {
                    ok = emit(d, (char)(hex_value(d->first) << 4 | hex_value(c)), write, context);
                } else {
                    ok = emit(d, '=', write, context) && emit(d, d->first, write, context) &&
                        plain(d, c, write, context);
                }
                break;
            default:
                if (c == '\n') { d->state = QP_NORMAL; }
                break;
        }
        if (!ok) { return false; }
    }
    return flush(d->out, &d->out_used, write, context);
}

bool qp_decode_end(struct qp_decoder *d, qp_write write, void *context)
{
    /* A final "=" is dropped; "=X" is kept as it is. */
    bool ok = d->state != QP_HEX || (emit(d, '=', write, context) && emit(d, d->first, write, context));
    d->state = QP_NORMAL;
    return ok && flush(d->out, &d->out_used, write, context);
}
