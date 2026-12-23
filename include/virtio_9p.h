#ifndef OUROS_VIRTIO_9P_H
#define OUROS_VIRTIO_9P_H
#include <stdbool.h>
#include <stdint.h>
bool virtio_9p_command(const char *line, uintptr_t dtb);
#endif
