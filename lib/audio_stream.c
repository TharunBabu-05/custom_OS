#include "audio_stream.h"
#include "pcm_mix.h"
#include <string.h>

_Static_assert(sizeof(struct audio_ring) <= AUDIO_SHARED_BYTES, "audio ring fits its shared mapping");
bool audio_format_valid(const struct audio_format *format)
{
    return format->rate >= 8000 && format->rate <= 96000 && (format->channels == 1 || format->channels == 2) &&
        format->volume <= 100;
}
static int16_t clamp(int32_t n) { return n > INT16_MAX ? INT16_MAX : n < INT16_MIN ? INT16_MIN : (int16_t)n; }
void audio_mix_block(struct audio_source sources[AUDIO_STREAMS], int16_t *output, size_t frames)
{
    if (frames > AUDIO_BLOCK_FRAMES) { return; }
    int32_t sums[AUDIO_BLOCK_FRAMES * 2];
    memset(sums, 0, frames * 2 * sizeof(sums[0]));
    for (unsigned i = 0; i < AUDIO_STREAMS; ++i) {
        struct audio_source *source = &sources[i];
        struct audio_ring *ring = source->ring;
        if (!ring || !audio_format_valid(&source->format)) { continue; }
        unsigned read = __atomic_load_n(&ring->consumed, __ATOMIC_RELAXED);
        unsigned write = __atomic_load_n(&ring->produced, __ATOMIC_ACQUIRE);
        unsigned available = write - read;
        if (available > AUDIO_RING_FRAMES) { continue; }
        unsigned phase = source->phase, channels = source->format.channels;
        for (size_t frame = 0; frame < frames && available; ++frame) {
            unsigned current = read % AUDIO_RING_FRAMES,
                     next = available > 1 ? (read + 1) % AUDIO_RING_FRAMES : current;
            for (unsigned ch = 0; ch < 2; ++ch) {
                unsigned offset = channels == 1 ? 0 : ch;
                int32_t a = ring->samples[current * channels + offset], b = ring->samples[next * channels + offset];
                int32_t sample = a + (int32_t)((int64_t)(b - a) * phase / PCM_RATE);
                sums[2 * frame + ch] += sample * (int32_t)source->format.volume / 100;
            }
            phase += source->format.rate;
            unsigned step = phase / PCM_RATE;
            phase %= PCM_RATE;
            if (step > available) {
                step = available;
                phase = 0;
            }
            read += step;
            available -= step;
        }
        source->phase = phase;
        __atomic_store_n(&ring->consumed, read, __ATOMIC_RELEASE);
    }
    for (size_t i = 0; i < frames * 2; ++i) { output[i] = clamp(sums[i]); }
}
