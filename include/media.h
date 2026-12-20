#ifndef OUROS_MEDIA_H
#define OUROS_MEDIA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    MEDIA_AUDIO_RATE = 48000,
    MEDIA_AUDIO_CHANNELS = 2,
    MEDIA_AUDIO_BITS = 16
};

struct media_uac1_info {
    bool valid;
    bool has_playback;
    bool has_capture;
    uint8_t ac_interface;
    uint8_t as_out_interface;
    uint8_t as_in_interface;
    uint8_t out_alternate,in_alternate,out_interval;
    uint8_t out_endpoint;
    uint8_t in_endpoint;
    uint8_t out_channels;
    uint8_t out_bits;
    uint8_t in_channels;
    uint8_t in_bits;
    uint16_t out_max_packet;
    uint16_t in_max_packet;
    uint32_t out_sample_rate;
    uint32_t in_sample_rate;
};

struct media_pcm_stats {
    uint32_t frames;
    uint16_t peak_left;
    uint16_t peak_right;
    uint32_t zero_crossings_left;
    uint64_t energy_sum;
    bool non_silent;
};

enum { HDMI_EDID_MAX_MODES=32, HDMI_EDID_MAX_BLOCKS=8 };
struct hdmi_edid_mode { uint16_t width,height,refresh_hz; };
struct hdmi_edid_info {
    struct hdmi_edid_mode modes[HDMI_EDID_MAX_MODES];
    unsigned count;
    bool basic_audio,pcm_stereo_48k16;
};
bool media_edid_parse(const unsigned char *blocks,size_t bytes,struct hdmi_edid_info *out);
enum { HDMI_PCM_BLOCK_FRAMES=192 };
bool media_hdmi_pcm_block(const int16_t *stereo,size_t frames,unsigned volume,uint32_t *words,size_t capacity);

struct media_dt_node_status {
    const char *path;
    const char *kind;
    bool present;
    bool enabled;
};

struct media_dt_report {
    unsigned total;
    unsigned enabled_count;
    struct media_dt_node_status nodes[10];
};

bool media_uac1_parse(const unsigned char *config_desc, size_t bytes, struct media_uac1_info *out);
/* Full-speed, 48 kHz, stereo 16-bit PCM, one USB frame. */
bool media_uac1_packet(const struct media_uac1_info *,const int16_t *,size_t frames,uint8_t *,size_t capacity);
void media_pcm_generate_tone(int16_t *stereo_frames, size_t frames, uint32_t sample_rate,
                             uint32_t freq_hz, int16_t amplitude);
bool media_pcm_analyze(const int16_t *stereo_frames, size_t frames, struct media_pcm_stats *out);

bool media_yuyv_to_xrgb8888(const uint8_t *yuyv, size_t yuyv_bytes,
                            uint32_t width, uint32_t height,
                            uint32_t *xrgb_out, size_t out_pixels);
bool media_rgb888_to_xrgb8888(const uint8_t *rgb, size_t rgb_bytes,
                              uint32_t width, uint32_t height,
                              uint32_t *xrgb_out, size_t out_pixels);
uint32_t media_frame_fnv1a(const uint32_t *pixels, size_t pixel_count);
bool media_dt_inspect(const void *dtb, size_t bytes, struct media_dt_report *out);
bool media_command(const char *line, uintptr_t dtb);

#endif
