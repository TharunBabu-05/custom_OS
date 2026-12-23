
#ifndef OUROS_TUNNEL_H
#define OUROS_TUNNEL_H
#include "ramfs.h"
#include "user_abi.h"

enum fs_result tunnel_control(uint64_t owner, unsigned request, const void *, size_t);
void tunnel_release(uint64_t owner);
enum fs_result tunnel_read(uint64_t owner, void *, size_t, size_t *);
enum fs_result tunnel_write(uint64_t owner, const void *, size_t, size_t *);
unsigned tunnel_ready(uint64_t owner);
bool tunnel_route(const void *packet, size_t size);
bool tunnel_peer6(const uint8_t address[16]);
bool tunnel_peer4(const uint8_t address[4]);
bool tunnel_get_peer6(uint8_t address[16]);
bool tunnel_forwarding(void);
enum fs_result tunnel_output(const void *, size_t);
const uint8_t *tunnel_input(size_t *);
void tunnel_input_done(void);
bool tunnel_packet(const void *, size_t);
#endif
