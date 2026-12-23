#ifndef OUROS_AUDIO_CLIENT_H
#define OUROS_AUDIO_CLIENT_H
#include "audio_stream.h"

struct audio_client {
    struct audio_ring *ring;
    int64_t fd, deadline;
    unsigned channels;
};
bool audio_client_open(struct audio_client *, const struct audio_format *, uint32_t frames);
bool audio_client_write(struct audio_client *, const int16_t *, unsigned frames);
bool audio_client_close(struct audio_client *, bool drain);
#endif
