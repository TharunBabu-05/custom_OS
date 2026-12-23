#ifndef OUROS_PACKET_CAPTURE_H
#define OUROS_PACKET_CAPTURE_H

#include "user_abi.h"
#include <stdbool.h>

int64_t packet_capture_start(uint64_t owner, const void *filter, size_t bytes);
int64_t packet_capture_read(uint64_t owner, struct uos_capture_record *record);
int64_t packet_capture_stop(uint64_t owner);
void packet_capture_frame(unsigned interface, unsigned direction, unsigned type, const void *frame, size_t bytes);

#endif
