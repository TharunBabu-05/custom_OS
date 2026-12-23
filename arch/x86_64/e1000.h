#ifndef OUROS_X86_E1000_H
#define OUROS_X86_E1000_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { E1000_FRAME_MAX = 1514, E1000_RING_SIZE = 16 };
bool e1000_start(uintptr_t registers, uint8_t mac[6]);
void e1000_stop(void);
bool e1000_link(void);
bool e1000_can_send(void);
bool e1000_send(const void *frame, size_t bytes);
bool e1000_receive(void *frame, size_t *bytes);
#endif
