#ifndef OUROS_AUDIO_STREAM_H
#define OUROS_AUDIO_STREAM_H
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
/* A 1,016-frame client ring (42 ms at 24 kHz), the most a 4 KiB /tmp file
 * holds: 512 frames let two descheduled clients starve the mixer for 27 ms
 * in a 10-minute run (task 601). Frames sit at counter % 1016 for producer
 * and consumer alike; when the 32-bit counters wrap, about once a day at
 * 48 kHz, one ring's worth of frames may land on stale slots. */
enum { AUDIO_RING_FRAMES = 1016, AUDIO_STREAMS = 4, AUDIO_BLOCK_FRAMES = 128, AUDIO_SHARED_BYTES = 4096 };
#define AUDIO_SOCKET "/tmp/audio"
struct audio_format {
    uint32_t rate, channels, volume;
};
struct audio_ring {
    uint32_t consumed, produced;
    int16_t samples[AUDIO_RING_FRAMES * 2];
};
struct audio_source {
    struct audio_ring *ring;
    struct audio_format format;
    uint32_t phase;
};
bool audio_format_valid(const struct audio_format *);
void audio_mix_block(struct audio_source sources[AUDIO_STREAMS], int16_t *, size_t frames);
#endif
