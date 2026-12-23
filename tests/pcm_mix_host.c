#include "pcm_mix.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(void)
{
    static const int16_t samples[] = {30000, -30000, -30000, 30000};
    struct pcm_mix mix = {0};
    int16_t stereo[6];
    assert(pcm_add_samples(&mix, samples, 2, 2, PCM_GAIN, PCM_GAIN / 2));
    pcm_render(&mix, stereo, 3);
    const int16_t expected[] = {15000, -15000, -15000, 15000, 0, 0};
    assert(!memcmp(stereo, expected, sizeof(expected)));
    for (unsigned i = 0; i < PCM_VOICES; ++i) { assert(pcm_add_samples(&mix, samples, 2, 2, PCM_GAIN, 0)); }
    assert(!pcm_add_samples(&mix, samples, 2, 2, PCM_GAIN, 0));
    pcm_render(&mix, stereo, 2);
    assert(stereo[0] == INT16_MAX && stereo[1] == 0 && stereo[2] == INT16_MIN && stereo[3] == 0);
    assert(!pcm_add_tone(&mix, 440, 8, 6, 3, PCM_GAIN, PCM_GAIN / 2));
    assert(pcm_add_tone(&mix, 440, 8, 2, 2, PCM_GAIN, PCM_GAIN / 2));
    assert(pcm_add_tone(&mix, 659, 8, 2, 2, PCM_GAIN / 2, PCM_GAIN));
    struct pcm_mix split = mix;
    int16_t a[18], b[18];
    pcm_render(&mix, a, 9);
    pcm_render(&split, b, 3);
    pcm_render(&split, b + 6, 6);
    assert(!memcmp(a, b, sizeof(a)));
    assert(!a[0] && !a[1] && !a[14] && !a[15] && !a[16] && !a[17]);
    assert(a[4] != 0 && a[5] != 0 && a[4] != a[5]);
    puts("PASS: sampled PCM, stereo gain, voice limit, saturation and envelope across DMA periods.");
    return 0;
}
