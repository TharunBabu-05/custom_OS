#ifndef OS_PCM_MIX_H
#define OS_PCM_MIX_H
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

enum { PCM_RATE = 48000, PCM_GAIN = 32768, PCM_VOICES = 8 };
struct pcm_voice {
    const int16_t *samples;
    uint32_t frames, position, attack, release, phase, step;
    uint16_t gain, pan;
    uint8_t channels;
};
struct pcm_mix {
    struct pcm_voice voices[PCM_VOICES];
};
bool pcm_add_tone(
    struct pcm_mix *, unsigned hz, uint32_t frames, uint32_t attack, uint32_t release, unsigned gain, unsigned pan);
bool pcm_add_samples(
    struct pcm_mix *, const int16_t *, unsigned channels, uint32_t frames, unsigned gain, unsigned pan);
void pcm_render(struct pcm_mix *, int16_t *stereo, size_t frames);
#endif
