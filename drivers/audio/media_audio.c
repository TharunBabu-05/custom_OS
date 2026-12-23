#include "media.h"

bool media_hdmi_pcm_block(const int16_t *stereo, size_t frames, unsigned volume, uint32_t *words, size_t capacity)
{
    /* Consumer linear PCM, 48 kHz, 16-bit samples in IEC 60958 subframes. */
    static const unsigned char status[24] = {0, 0, 0, 2, 2};
    if (!stereo || !words || frames != HDMI_PCM_BLOCK_FRAMES || capacity < 2 * frames || volume > 100) { return false; }
    for (unsigned frame = 0; frame < frames; ++frame) {
        for (unsigned channel = 0; channel < 2; ++channel) {
            int32_t sample = (int32_t)stereo[2 * frame + channel] * (int32_t)volume / 100;
            uint32_t word = (uint32_t)(uint16_t)sample << 12;
            word |= (uint32_t)((status[frame / 8] >> (frame % 8)) & 1u) << 30;
            unsigned parity = 0;
            for (unsigned bit = 4; bit < 31; ++bit) { parity ^= (word >> bit) & 1u; }
            word |= parity << 31;
            word |= channel ? 4u : frame ? 2u : 8u;
            words[2 * frame + channel] = word;
        }
    }
    return true;
}

enum {
    UAC_DESC_DEVICE = 1,
    UAC_DESC_CONFIG = 2,
    UAC_DESC_INTERFACE = 4,
    UAC_DESC_ENDPOINT = 5,
    UAC_DESC_CS_INTERFACE = 0x24,
    UAC_SUBCLASS_CONTROL = 1,
    UAC_SUBCLASS_STREAMING = 2,
    UAC_AS_GENERAL = 1,
    UAC_FORMAT_TYPE = 2,
    UAC_FORMAT_TYPE_I = 1,
    UAC_FORMAT_PCM = 1
};

static uint16_t le16(const unsigned char *p) { return (uint16_t)(p[0] | ((uint16_t)p[1] << 8)); }

static uint32_t le24(const unsigned char *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16); }

bool media_uac1_parse(const unsigned char *config_desc, size_t bytes, struct media_uac1_info *out)
{
    if (!config_desc || !out || bytes < 9 || config_desc[0] != 9 || config_desc[1] != UAC_DESC_CONFIG ||
        le16(config_desc + 2) != bytes || !config_desc[4]) {
        return false;
    }

    struct media_uac1_info info = {0};
    bool has_ac = false;
    bool in_as = false;
    uint8_t cur_iface = 0;
    uint8_t cur_alt = 0;
    bool cur_pcm = false;
    uint8_t cur_ch = 0;
    uint8_t cur_bits = 0;
    uint32_t cur_rate = 0;

    for (size_t at = 9; at < bytes;) {
        if (bytes - at < 2 || config_desc[at] < 2 || config_desc[at] > bytes - at) { return false; }
        unsigned len = config_desc[at];
        unsigned type = config_desc[at + 1];
        const unsigned char *d = config_desc + at;

        if (type == UAC_DESC_INTERFACE) {
            if (len < 9) { return false; }
            cur_iface = d[2];
            cur_alt = d[3];
            in_as = (d[5] == 1u && d[6] == UAC_SUBCLASS_STREAMING);
            cur_pcm = false;
            cur_ch = 0;
            cur_bits = 0;
            cur_rate = 0;
            if (d[5] == 1u && d[6] == UAC_SUBCLASS_CONTROL && cur_alt == 0) {
                has_ac = true;
                info.ac_interface = cur_iface;
            }
        } else if (type == UAC_DESC_CS_INTERFACE && in_as && cur_alt != 0) {
            if (len >= 7 && d[2] == UAC_AS_GENERAL) {
                cur_pcm = le16(d + 5) == UAC_FORMAT_PCM;
            } else if (len >= 11 && d[2] == UAC_FORMAT_TYPE && d[3] == UAC_FORMAT_TYPE_I && d[7] >= 1 &&
                       len >= 8u + 3u * d[7] && d[5] == (d[6] + 7u) / 8u) {
                cur_ch = d[4];
                cur_bits = d[6];
                cur_rate = le24(d + 8);
            }
        } else if (type == UAC_DESC_ENDPOINT && in_as && cur_alt != 0) {
            if (len < 7) { return false; }
            if ((d[3] & 0x33u) == 1u && d[6] && cur_pcm && cur_ch >= 1u && cur_ch <= 8u &&
                (cur_bits == 16u || cur_bits == 24u || cur_bits == 32u) && cur_rate >= 8000u && cur_rate <= 192000u) {
                uint16_t maxp = (uint16_t)(le16(d + 4) & 0x07ffu);
                if (maxp) {
                    if (d[2] & 0x80u) {
                        if (!info.has_capture) {
                            info.has_capture = true;
                            info.as_in_interface = cur_iface;
                            info.in_alternate = cur_alt;
                            info.in_endpoint = d[2];
                            info.in_channels = cur_ch;
                            info.in_bits = cur_bits;
                            info.in_max_packet = maxp;
                            info.in_sample_rate = cur_rate;
                        }
                    } else if (!info.has_playback) {
                        info.has_playback = true;
                        info.as_out_interface = cur_iface;
                        info.out_alternate = cur_alt;
                        info.out_interval = d[6];
                        info.out_endpoint = d[2];
                        info.out_channels = cur_ch;
                        info.out_bits = cur_bits;
                        info.out_max_packet = maxp;
                        info.out_sample_rate = cur_rate;
                    }
                }
            }
        }
        at += len;
    }

    info.valid = has_ac && (info.has_playback || info.has_capture);
    if (!info.valid) { return false; }
    *out = info;
    return true;
}

bool media_uac1_packet(
    const struct media_uac1_info *info, const int16_t *pcm, size_t frames, uint8_t *packet, size_t capacity)
{
    if (!info || !info->valid || !info->has_playback || !info->out_alternate || info->out_interval != 1 ||
        info->out_bits != 16 || info->out_channels != 2 || info->out_sample_rate != 48000 ||
        info->out_max_packet < 192 || !pcm || !packet || frames != 48 || capacity < 192) {
        return false;
    }
    for (unsigned i = 0; i < 96; ++i) {
        uint16_t sample = (uint16_t)pcm[i];
        packet[i * 2] = (uint8_t)sample;
        packet[i * 2 + 1] = (uint8_t)(sample >> 8);
    }
    return true;
}

void media_pcm_generate_tone(
    int16_t *stereo_frames, size_t frames, uint32_t sample_rate, uint32_t freq_hz, int16_t amplitude)
{
    if (!stereo_frames || !frames || !sample_rate || !freq_hz) { return; }
    /* Integer triangle/sine-like quadrature using fixed-point phase accumulator (no FP). */
    uint64_t step = (((uint64_t)freq_hz) << 32) / sample_rate;
    uint32_t phase = 0;
    for (size_t i = 0; i < frames; ++i) {
        uint32_t quad = phase >> 30;
        uint32_t frac = (phase >> 16) & 0x3fffu;
        int32_t tri = (quad & 1u) ? (int32_t)(0x4000u - frac) : (int32_t)frac;
        if (quad >= 2u) { tri = -tri; }
        int16_t left = (int16_t)((tri * amplitude) / 0x4000);
        int16_t right = (int16_t)(left / 2);
        stereo_frames[i * 2] = left;
        stereo_frames[i * 2 + 1] = right;
        phase += (uint32_t)step;
    }
}

static uint16_t abs_s16(int16_t v)
{
    int32_t x = v;
    return (uint16_t)(x < 0 ? -x : x);
}

bool media_pcm_analyze(const int16_t *stereo_frames, size_t frames, struct media_pcm_stats *out)
{
    if (!stereo_frames || !out || !frames || frames > 0x10000000u) { return false; }
    struct media_pcm_stats s = {.frames = (uint32_t)frames};
    int16_t prev = 0;
    for (size_t i = 0; i < frames; ++i) {
        int16_t l = stereo_frames[i * 2];
        int16_t r = stereo_frames[i * 2 + 1];
        uint16_t al = abs_s16(l), ar = abs_s16(r);
        if (al > s.peak_left) { s.peak_left = al; }
        if (ar > s.peak_right) { s.peak_right = ar; }
        s.energy_sum += (uint64_t)al * al + (uint64_t)ar * ar;
        if (i && ((prev < 0 && l >= 0) || (prev >= 0 && l < 0))) { ++s.zero_crossings_left; }
        prev = l;
    }
    s.non_silent = s.peak_left > 0 || s.peak_right > 0;
    *out = s;
    return true;
}
