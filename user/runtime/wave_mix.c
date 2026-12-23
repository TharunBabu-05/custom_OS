#include "pcm_mix.h"

static struct pcm_voice *free_voice(struct pcm_mix *mix, unsigned gain, unsigned pan)
{
    if (!mix || gain > PCM_GAIN || pan > PCM_GAIN) { return 0; }
    for (unsigned i = 0; i < PCM_VOICES; ++i) {
        if (mix->voices[i].position >= mix->voices[i].frames) { return &mix->voices[i]; }
    }
    return 0;
}

bool pcm_add_tone(
    struct pcm_mix *mix, unsigned hz, uint32_t frames, uint32_t attack, uint32_t release, unsigned gain, unsigned pan)
{
    struct pcm_voice *voice = free_voice(mix, gain, pan);
    if (!voice || !hz || hz >= PCM_RATE / 2 || !frames || attack > frames || release > frames - attack) {
        return false;
    }
    *voice = (struct pcm_voice){
        .frames = frames,
        .attack = attack,
        .release = release,
        .step = (uint32_t)(((uint64_t)hz << 32) / PCM_RATE),
        .gain = (uint16_t)gain,
        .pan = (uint16_t)pan};
    return true;
}

bool pcm_add_samples(
    struct pcm_mix *mix, const int16_t *samples, unsigned channels, uint32_t frames, unsigned gain, unsigned pan)
{
    struct pcm_voice *voice = free_voice(mix, gain, pan);
    if (!voice || !samples || (channels != 1 && channels != 2) || !frames || frames > UINT32_MAX / channels) {
        return false;
    }
    *voice = (struct pcm_voice){
        .samples = samples,
        .frames = frames,
        .gain = (uint16_t)gain,
        .pan = (uint16_t)pan,
        .channels = (uint8_t)channels};
    return true;
}

static int16_t saturate(int32_t value)
{ return value > INT16_MAX ? INT16_MAX : value < INT16_MIN ? INT16_MIN : (int16_t)value; }

void pcm_render(struct pcm_mix *mix, int16_t *stereo, size_t frames)
{
    for (size_t frame = 0; frame < frames; ++frame) {
        int32_t left = 0, right = 0;
        for (unsigned i = 0; i < PCM_VOICES; ++i) {
            struct pcm_voice *v = &mix->voices[i];
            if (v->position >= v->frames) { continue; }
            unsigned gain = v->gain;
            if (v->attack && v->position < v->attack) { gain = (unsigned)((uint64_t)gain * v->position / v->attack); }
            uint32_t remaining = v->frames - v->position - 1;
            if (v->release && remaining < v->release) { gain = (unsigned)((uint64_t)gain * remaining / v->release); }
            int32_t a, b;
            if (v->samples) {
                a = v->samples[v->position * v->channels];
                b = v->samples[v->position * v->channels + (v->channels - 1)];
            } else {
                unsigned phase = v->phase >> 16;
                unsigned triangle = phase < 32768 ? phase : 65535 - phase;
                a = b = (int32_t)(2 * triangle) - 32768;
                v->phase += v->step;
            }
            unsigned lg = PCM_GAIN - v->pan, rg = v->pan;
            left += (int32_t)((int64_t)a * gain * lg / (PCM_GAIN * PCM_GAIN));
            right += (int32_t)((int64_t)b * gain * rg / (PCM_GAIN * PCM_GAIN));
            ++v->position;
        }
        stereo[2 * frame] = saturate(left);
        stereo[2 * frame + 1] = saturate(right);
    }
}
