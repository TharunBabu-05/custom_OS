#include "synth.h"

static const int steps[] = {7,     8,     9,     10,    11,    12,    13,    14,    16,    17,    19,   21,    23,
                            25,    28,    31,    34,    37,    41,    45,    50,    55,    60,    66,   73,    80,
                            88,    97,    107,   118,   130,   143,   157,   173,   190,   209,   230,  253,   279,
                            307,   337,   371,   408,   449,   494,   544,   598,   658,   724,   796,  876,   963,
                            1060,  1166,  1282,  1411,  1552,  1707,  1878,  2066,  2272,  2499,  2749, 3024,  3327,
                            3660,  4026,  4428,  4871,  5358,  5894,  6484,  7132,  7845,  8630,  9493, 10442, 11487,
                            12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767};
static const int index_delta[] = {-1, -1, -1, -1, 2, 4, 6, 8};

static int16_t saturate(int value) { return (int16_t)(value > 32767 ? 32767 : value < -32768 ? -32768 : value); }

size_t ima_frames(size_t bytes, unsigned channels)
{
    if ((channels != 1 && channels != 2) || bytes < 4 * channels || bytes > (SIZE_MAX / 2) ||
        (channels == 2 && bytes % 8)) {
        return 0;
    }
    return 1 + (bytes - 4 * channels) * 2 / channels;
}
size_t ima_decode(const unsigned char *data, size_t bytes, unsigned channels, int16_t *out, size_t capacity)
{
    size_t frames = ima_frames(bytes, channels);
    if (!data || !out || !frames || frames > capacity) { return 0; }
    int predictor[2], index[2];
    for (unsigned ch = 0; ch < channels; ++ch) {
        unsigned raw = data[ch * 4] | (unsigned)data[ch * 4 + 1] << 8;
        predictor[ch] = (int)raw - (raw >= 32768 ? 65536 : 0);
        index[ch] = data[ch * 4 + 2];
        if (index[ch] >= 89 || data[ch * 4 + 3]) { return 0; }
        out[ch] = (int16_t)predictor[ch];
    }
    size_t frame = 1;
    for (size_t at = 4 * channels; at < bytes;) {
        unsigned group = channels == 2 ? 4 : (bytes - at >= 4 ? 4 : (unsigned)(bytes - at));
        for (unsigned ch = 0; ch < channels; ++ch) {
            for (unsigned i = 0; i < group * 2; ++i) {
                unsigned code = (data[at + i / 2] >> (4 * (i % 2))) & 15;
                int step = steps[index[ch]], diff = step >> 3;
                if (code & 1) { diff += step >> 2; }
                if (code & 2) { diff += step >> 1; }
                if (code & 4) { diff += step; }
                predictor[ch] = saturate(predictor[ch] + (code & 8 ? -diff : diff));
                out[(frame + i) * channels + ch] = (int16_t)predictor[ch];
                index[ch] += index_delta[code & 7];
                if (index[ch] < 0) { index[ch] = 0; }
                if (index[ch] > 88) { index[ch] = 88; }
            }
            at += group;
        }
        frame += group * 2;
    }
    return frames;
}

static const int16_t quarter[] = {0,     804,   1608,  2410,  3212,  4011,  4808,  5602,  6393,  7179,  7962,
                                  8739,  9512,  10278, 11039, 11793, 12539, 13279, 14010, 14732, 15446, 16151,
                                  16846, 17530, 18204, 18868, 19519, 20159, 20787, 21403, 22005, 22594, 23170,
                                  23731, 24279, 24811, 25329, 25832, 26319, 26790, 27245, 27683, 28105, 28510,
                                  28898, 29268, 29621, 29956, 30273, 30571, 30852, 31113, 31356, 31580, 31785,
                                  31971, 32137, 32285, 32412, 32521, 32609, 32678, 32728, 32757, 32767};
static int waveform(enum synth_wave wave, uint32_t phase)
{
    unsigned u = phase >> 16;
    if (wave == SYNTH_TRIANGLE) { return u < 32768 ? (int)u * 2 - 32768 : 98303 - (int)u * 2; }
    if (wave == SYNTH_SAW) { return (int)u - 32768; }
    if (wave == SYNTH_SQUARE) { return u < 32768 ? 32767 : -32767; }
    unsigned p = (phase >> 16) & 16383, quadrant = phase >> 30;
    if (quadrant & 1) { p = 16384 - p; }
    unsigned key = p >> 8, frac = p & 255;
    int value = quarter[key];
    if (frac) { value += (quarter[key + 1] - value) * (int)frac / 256; }
    return quadrant & 2 ? -value : value;
}
bool synth_note(struct synth *s, unsigned hz)
{
    if (!s || !s->rate || !hz || hz >= s->rate / 8 || s->count >= SYNTH_VOICES) { return false; }
    unsigned step = (unsigned)(((uint64_t)hz << 32) / s->rate);
    s->voices[s->count++] = (struct synth_voice){.step = step, .mod_step = step * 2};
    return true;
}
void synth_render(struct synth *s, int16_t *out, size_t frames)
{
    unsigned attack = s->rate / 100, decay = s->rate / 20, release = s->rate / 12;
    if (attack > s->length / 4) { attack = s->length / 4; }
    if (decay > s->length / 4) { decay = s->length / 4; }
    if (release > s->length / 3) { release = s->length / 3; }
    for (size_t i = 0; i < frames; ++i) {
        if (!s->count || s->frame >= s->length) {
            out[i] = 0;
            continue;
        }
        unsigned at = s->frame++, left = s->length - at - 1;
        int envelope = 22938;
        if (at < attack) {
            envelope = (int)((uint64_t)32767 * at / attack);
        } else if (at - attack < decay) {
            envelope = 32767 - (int)((uint64_t)9829 * (at - attack) / decay);
        }
        if (left < release) { envelope = (int)((uint64_t)envelope * left / release); }
        int sum = 0;
        for (unsigned v = 0; v < s->count; ++v) {
            struct synth_voice *note = &s->voices[v];
            uint32_t phase = note->carrier;
            if (s->fm) { phase += (uint32_t)(waveform(SYNTH_SINE, note->modulator) * 12288); }
            sum += waveform(s->wave, phase);
            note->carrier += note->step;
            note->modulator += note->mod_step;
        }
        out[i] = saturate((sum / (int)s->count) * envelope / 32768);
    }
}
