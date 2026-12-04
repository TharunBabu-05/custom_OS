#ifndef OUROS_WEBSOCKET_H
#define OUROS_WEBSOCKET_H
#include "http1.h"

bool websocket_accept_key(const char *key,char out[29]);
bool websocket_upgrade(struct http1_io *,const struct http1_message *);
bool websocket_send(struct http1_io *,unsigned opcode,const void *,size_t);
/* Returns 1 for a handled control frame, 0 for close, -1 on protocol or I/O error. */
int websocket_control(struct http1_io *);
#endif
