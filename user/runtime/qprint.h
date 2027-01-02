#ifndef OUROS_QPRINT_H
#define OUROS_QPRINT_H
/* qprint (task 698): RFC 2045 quoted-printable encoding and decoding, with
 * the choices of Python's quopri (binascii.b2a_qp and a2b_qp), streaming
 * and independent of files so host tests can drive it. */
#include <stdbool.h>
#include <stddef.h>

typedef bool (*qp_write)(void *context, const char *data, size_t bytes);
enum { QP_LINE = 76, QP_PROBE = 4096, QP_OUT = 256 };

/* Encoding: lines end as the input's first line does (CRLF or LF), and
 * that ending is only known at the input's first LF, so up to QP_PROBE
 * bytes are held until then (later, LF is assumed). quotetabs encodes
 * every space and tab; binary encodes CR and LF too; header writes a
 * space as "_" and encodes "_" (RFC 2047). */
struct qp_encoder {
    bool quotetabs, binary, header, decided, crlf;
    bool pending_set;
    unsigned char pending; /* the byte waiting for the one after it */
    char held; /* a literal space or tab not yet written, or 0 */
    unsigned column;
    size_t probed, out_used;
    unsigned char probe[QP_PROBE];
    char out[QP_OUT];
};
void qp_encode_init(struct qp_encoder *, bool quotetabs, bool binary, bool header);
bool qp_encode_feed(struct qp_encoder *, const unsigned char *data, size_t bytes, qp_write, void *context);
bool qp_encode_end(struct qp_encoder *, qp_write, void *context);

/* Decoding: "=XX" in either case is a byte, "=" before a line end is a
 * soft break, and anything else after "=" is kept as it is. */
struct qp_decoder {
    bool header;
    unsigned state;
    char first;
    size_t out_used;
    char out[QP_OUT];
};
void qp_decode_init(struct qp_decoder *, bool header);
bool qp_decode_feed(struct qp_decoder *, const char *text, size_t bytes, qp_write, void *context);
bool qp_decode_end(struct qp_decoder *, qp_write, void *context);
#endif
