#ifndef OUROS_SYNTH_H
#define OUROS_SYNTH_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { SYNTH_VOICES = 8 };
enum synth_wave { SYNTH_SINE, SYNTH_TRIANGLE, SYNTH_SAW, SYNTH_SQUARE };
struct synth_voice {
    uint32_t carrier, modulator, step, mod_step;
};
struct synth {
    struct synth_voice voices[SYNTH_VOICES];
    unsigned count, rate, frame, length;
    enum synth_wave wave;
    bool fm;
};
size_t ima_frames(size_t block_bytes, unsigned channels);
size_t ima_decode(const unsigned char *, size_t, unsigned channels, int16_t *, size_t frame_capacity);
bool synth_note(struct synth *, unsigned hz);
void synth_render(struct synth *, int16_t *output, size_t frames);
#endif
