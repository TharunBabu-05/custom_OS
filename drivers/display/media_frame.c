#include "media.h"
#include "dt_property.h"
#include "dt_resources.h"

static uint8_t clamp_u8(int32_t v)
{
    if (v < 0) { return 0; }
    if (v > 255) { return 255; }
    return (uint8_t)v;
}

static uint32_t yuv_to_xrgb(int32_t y, int32_t u, int32_t v)
{
    int32_t c = y - 16;
    int32_t d = u - 128;
    int32_t e = v - 128;
    uint8_t r = clamp_u8((298 * c + 409 * e + 128) >> 8);
    uint8_t g = clamp_u8((298 * c - 100 * d - 208 * e + 128) >> 8);
    uint8_t b = clamp_u8((298 * c + 516 * d + 128) >> 8);
    return 0xff000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
}

bool media_yuyv_to_xrgb8888(const uint8_t *yuyv, size_t yuyv_bytes,
                            uint32_t width, uint32_t height,
                            uint32_t *xrgb_out, size_t out_pixels)
{
    if (!yuyv || !xrgb_out || !width || !height || (width & 1u) || width > 8192u || height > 8192u) {
        return false;
    }
    uint64_t pixels = (uint64_t)width * height;
    if (pixels > out_pixels || pixels * 2u > yuyv_bytes) {
        return false;
    }
    size_t out_idx = 0;
    for (uint64_t p = 0; p < pixels; p += 2) {
        const uint8_t *src = yuyv + p * 2u;
        int32_t y0 = src[0], u = src[1], y1 = src[2], v = src[3];
        xrgb_out[out_idx++] = yuv_to_xrgb(y0, u, v);
        xrgb_out[out_idx++] = yuv_to_xrgb(y1, u, v);
    }
    return true;
}

bool media_rgb888_to_xrgb8888(const uint8_t *rgb, size_t rgb_bytes,
                              uint32_t width, uint32_t height,
                              uint32_t *xrgb_out, size_t out_pixels)
{
    if (!rgb || !xrgb_out || !width || !height || width > 8192u || height > 8192u) {
        return false;
    }
    uint64_t pixels = (uint64_t)width * height;
    if (pixels > out_pixels || pixels * 3u > rgb_bytes) {
        return false;
    }
    for (size_t i = 0; i < (size_t)pixels; ++i) {
        const uint8_t *s = rgb + i * 3u;
        xrgb_out[i] = 0xff000000u | ((uint32_t)s[0] << 16) | ((uint32_t)s[1] << 8) | s[2];
    }
    return true;
}

uint32_t media_frame_fnv1a(const uint32_t *pixels, size_t pixel_count)
{
    uint32_t hash = 2166136261u;
    if (!pixels) { return 0; }
    for (size_t i = 0; i < pixel_count; ++i) {
        uint32_t px = pixels[i];
        for (unsigned byte = 0; byte < 4u; ++byte) {
            hash ^= (uint8_t)(px >> (byte * 8u));
            hash *= 16777619u;
        }
    }
    return hash;
}

bool media_dt_inspect(const void *dtb, size_t bytes, struct media_dt_report *out)
{
    static const struct { const char *path, *kind; } targets[] = {
        { "/axi/pcie@1000120000/rp1/audio_out@94000", "rp1-audio-out" },
        { "/axi/pcie@1000120000/rp1/i2s@a0000", "designware-i2s" },
        { "/axi/pcie@1000120000/rp1/csi@110000", "rp1-cfe-csi0" },
        { "/axi/pcie@1000120000/rp1/csi@128000", "rp1-cfe-csi1" },
        { "/axi/pcie@1000120000/rp1/dsi@110000", "rp1-dsi0" },
        { "/axi/pcie@1000120000/rp1/dsi@128000", "rp1-dsi1" },
        { "/axi/pisp_be@880000", "pisp-be" },
        { "/axi/v3d@2000000", "v3d" },
        { "/hvs@107c580000", "bcm2712-hvs" }
    };
    if (!out) { return false; }
    *out = (struct media_dt_report){0};
    if (!dtb || bytes < 40) { return false; }
    struct dt_node root;
    if (dt_find_node(dtb, bytes, "/", &root) != DT_FOUND) { return false; }
    out->total = (unsigned)(sizeof(targets) / sizeof(targets[0]));
    for (unsigned i = 0; i < out->total; ++i) {
        struct dt_node node;
        bool present = dt_find_node(dtb, bytes, targets[i].path, &node) == DT_FOUND;
        bool enabled = present && dt_device_state(dtb, bytes, targets[i].path) == DT_ENABLED;
        out->nodes[i] = (struct media_dt_node_status){
            .path = targets[i].path,
            .kind = targets[i].kind,
            .present = present,
            .enabled = enabled
        };
        if (enabled) { ++out->enabled_count; }
    }
    return true;
}

#if !__STDC_HOSTED__
#include "console.h"

static bool media_same(const char *a, const char *b)
{
    while (*a && *a == *b) { ++a; ++b; }
    return *a == *b;
}

bool media_command(const char *line, uintptr_t dtb)
{
    if (!media_same(line, "mediacheck")) { return false; }

    /* Verify bounded camera YUYV -> XRGB8888 and RGB888 -> XRGB8888 conversions + PCM checks. */
    uint8_t yuyv[16 * 8 * 2];
    uint8_t rgb[16 * 8 * 3];
    uint32_t px_a[16 * 8], px_b[16 * 8];
    for (unsigned i = 0; i < sizeof(yuyv); i += 4) {
        yuyv[i] = (uint8_t)(40u + (i & 63u));
        yuyv[i + 1] = 96u;
        yuyv[i + 2] = (uint8_t)(80u + (i & 63u));
        yuyv[i + 3] = 160u;
    }
    for (unsigned i = 0; i < sizeof(rgb); i += 3) {
        rgb[i] = 0x20u;
        rgb[i + 1] = 0x60u;
        rgb[i + 2] = 0xa0u;
    }
    bool conv_ok = media_yuyv_to_xrgb8888(yuyv, sizeof(yuyv), 16u, 8u, px_a, 128u) &&
                   media_rgb888_to_xrgb8888(rgb, sizeof(rgb), 16u, 8u, px_b, 128u);
    uint32_t hash = conv_ok ? media_frame_fnv1a(px_a, 128u) : 0u;

    int16_t pcm[256 * 2];
    media_pcm_generate_tone(pcm, 256u, MEDIA_AUDIO_RATE, 440u, 12000);
    struct media_pcm_stats pcm_stats;
    bool pcm_ok = media_pcm_analyze(pcm, 256u, &pcm_stats) && pcm_stats.non_silent &&
                  pcm_stats.zero_crossings_left >= 2u;

    static const unsigned char uac_desc[] = {
        9, 2, 70, 0, 2, 1, 0, 0x80, 50,
        9, 4, 0, 0, 0, 1, 1, 0, 0,
        9, 4, 1, 0, 0, 1, 2, 0, 0,
        9, 4, 1, 1, 1, 1, 2, 0, 0,
        7, 0x24, 1, 1, 1, 1, 0,
        11, 0x24, 2, 1, 2, 2, 16, 1, 0x80, 0xbb, 0x00,
        9, 5, 0x01, 0x09, 0xc0, 0x00, 1, 0, 0,
        7, 0x25, 1, 1, 0, 0, 0
    };
    struct media_uac1_info uac = {0};
    bool uac_ok = media_uac1_parse(uac_desc, sizeof(uac_desc), &uac) &&
                  uac.has_playback && uac.out_sample_rate == 48000u && uac.out_channels == 2u;

    struct media_dt_report dt = {0};
    bool has_dt = dtb && media_dt_inspect((const void *)dtb, 0x200000, &dt);
    console_write("Media pipeline conv=");
    console_write(conv_ok ? "ok" : "fail");
    console_write(" yuyv_fnv1a=");
    console_hex(hash);
    console_write(" pcm=");
    console_write(pcm_ok ? "ok" : "fail");
    console_write(" uac1=");
    console_write(uac_ok ? "ok" : "fail");
    if (has_dt && dt.total) {
        console_write(" dt_media_nodes=");
        console_u64(dt.enabled_count);
        console_write("/");
        console_u64(dt.total);
    }
    console_write("\n");
    console_write(conv_ok && pcm_ok && uac_ok ?
        "PASS: media YUYV/RGB888 conversion, PCM tone stats, and UAC1 descriptor validation passed.\n" :
        "FAIL: media pipeline check failed.\n");
    return true;
}
#endif
