#ifndef OUROS_VIRTIO_BALLOON_H
#define OUROS_VIRTIO_BALLOON_H
#include <stdbool.h>
#ifndef OUROS_PI5
bool balloon_command(const char *);
void balloon_service(void);
bool balloon_poll_needed(void);
#else
static inline void balloon_service(void) {}
static inline bool balloon_poll_needed(void) { return false; }
#endif
#endif
