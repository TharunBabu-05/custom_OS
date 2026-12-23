#ifndef OUROS_AUDIO_STREAM_H
#define OUROS_AUDIO_STREAM_H
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
enum { AUDIO_RING_FRAMES = 512, AUDIO_STREAMS = 4, AUDIO_BLOCK_FRAMES = 128, AUDIO_SHARED_BYTES = 4096 };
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
