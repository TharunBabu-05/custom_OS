#ifndef OUROS_WEBSOCKET_H
#define OUROS_WEBSOCKET_H
#include "http1.h"

bool websocket_accept_key(const char *key, char out[29]);
bool websocket_upgrade(struct http1_io *, const struct http1_message *);
bool websocket_send(struct http1_io *, unsigned opcode, const void *, size_t);
/* Returns 1 for a handled control frame, 0 for close, -1 on protocol or I/O error. */
int websocket_control(struct http1_io *);
bool websocket_client_connect(struct http1_io *, const char *host, const char *path, const unsigned char nonce[16]);
bool websocket_send_masked(struct http1_io *, unsigned opcode, const void *, size_t, const unsigned char mask[4]);
/* Reads one complete text/control frame. 1=frame, 0=EOF, -1=invalid. */
int websocket_frame(struct http1_io *, bool masked, unsigned *opcode, void *, size_t capacity, size_t *bytes);
#endif
