#include "audio_client.h"
#include "synth.h"
#include "wave.h"
#include "text_io.h"
#include "libc.h"
#include <string.h>

struct ima_wave {
    uint32_t rate, channels, align, frames, data, bytes;
};
static bool read_at(int64_t fd, uint32_t at, void *data, size_t n)
{
    unsigned char *out = data;
    while (n) {
        size_t count = n > 512 ? 512 : n;
        if (uos_pread((uint64_t)fd, out, count, at) != (int64_t)count) { return false; }
        n -= count;
        out += count;
        at += (uint32_t)count;
    }
    return true;
}

static bool scan(int64_t fd, struct ima_wave *wave)
{
    unsigned char header[20];
    struct uos_file_info stat;
    if (uos_fstat((uint64_t)fd, &stat) || !read_at(fd, 0, header, 12) || memcmp(header, "RIFF", 4) ||
        memcmp(header + 8, "WAVE", 4)) {
        return false;
    }
    uint32_t size = wave_u32(header + 4);
    if (size < 4 || size > WAVE_MAX_RIFF_BYTES || (uint64_t)size + 8 > stat.bytes) { return false; }
    uint32_t end = size + 8, samples = 0, fact = 0;
    bool format = false, found_data = false, found_fact = false;
    for (uint32_t at = 12; at < end;) {
        if (end - at < 8 || !read_at(fd, at, header, 8)) { return false; }
        uint32_t bytes = wave_u32(header + 4), start = at + 8;
        if (bytes > end - start || (bytes & 1) > end - start - bytes) { return false; }
        if (!memcmp(header, "fmt ", 4)) {
            if (format || bytes < 20 || !read_at(fd, start, header, 20) || wave_u16(header) != 17 ||
                wave_u16(header + 14) != 4 || wave_u16(header + 16) < 2 || wave_u16(header + 16) > bytes - 18) {
                return false;
            }
            wave->channels = wave_u16(header + 2);
            wave->rate = wave_u32(header + 4);
            wave->align = wave_u16(header + 12);
            samples = wave_u16(header + 18);
            if (!samples || samples != ima_frames(wave->align, wave->channels) || wave->align > 8192 ||
                !audio_format_valid(&(struct audio_format){wave->rate, wave->channels, 100})) {
                return false;
            }
            format = true;
        } else if (!memcmp(header, "fact", 4)) {
            if (found_fact || bytes < 4 || !read_at(fd, start, header, 4)) { return false; }
            fact = wave_u32(header);
            found_fact = true;
        } else if (!memcmp(header, "data", 4)) {
            if (found_data || !bytes) { return false; }
            wave->data = start;
            wave->bytes = bytes;
            found_data = true;
        }
        at = start + bytes + (bytes & 1);
    }
    if (!format || !found_data) { return false; }
    unsigned last = wave->bytes % wave->align;
    size_t final = last ? ima_frames(last, wave->channels) : samples;
    if (!final) { return false; }
    uint32_t frames = (wave->bytes / wave->align) * samples + (last ? (uint32_t) final : 0);
    if (found_fact && (!fact || fact > frames || fact <= frames - final)) { return false; }
    wave->frames = found_fact ? fact : frames;
    return true;
}

static bool play(const char *path)
{
    int64_t fd = uos_open(path, UOS_READ);
    if (fd < 0) { return false; }
    struct ima_wave wave = {0};
    bool ok = scan(fd, &wave);
    unsigned char *bytes = ok ? malloc(wave.align) : NULL;
    size_t capacity = ima_frames(wave.align, wave.channels);
    int16_t *pcm = ok ? malloc(capacity * wave.channels * sizeof(*pcm)) : NULL;
    struct audio_client client = {.fd = -1};
    ok = ok && bytes && pcm &&
        audio_client_open(&client, &(struct audio_format){wave.rate, wave.channels, 70}, wave.frames);
    for (uint32_t offset = 0, left = wave.frames; ok && left;) {
        unsigned n = wave.bytes - offset < wave.align ? wave.bytes - offset : wave.align;
        size_t frames =
            read_at(fd, wave.data + offset, bytes, n) ? ima_decode(bytes, n, wave.channels, pcm, capacity) : 0;
        if (frames > left) { frames = left; }
        ok = frames && audio_client_write(&client, pcm, (unsigned)frames);
        offset += n;
        left -= (uint32_t)frames;
    }
    ok = audio_client_close(&client, ok) && ok;
    (void)uos_close((uint64_t)fd);
    free(pcm);
    free(bytes);
    return ok;
}
static bool number(unsigned i, unsigned limit, unsigned *n)
{
    char arg[12];
    return uos_arg(i, arg, sizeof(arg)) > 0 && text_count(arg, limit, n) && *n;
}
static int generate(const char *mode, unsigned argc)
{
    struct synth s = {.rate = 48000};
    if (!strcmp(mode, "fm")) {
        s.fm = true;
    } else if (!strcmp(mode, "sine")) {
        s.wave = SYNTH_SINE;
    } else if (!strcmp(mode, "triangle")) {
        s.wave = SYNTH_TRIANGLE;
    } else if (!strcmp(mode, "saw")) {
        s.wave = SYNTH_SAW;
    } else if (!strcmp(mode, "square")) {
        s.wave = SYNTH_SQUARE;
    } else {
        return 2;
    }
    unsigned ms, hz;
    if (argc < 4 || argc > 3 + SYNTH_VOICES || !number(2, 30000, &ms)) { return 2; }
    s.length = ms * 48;
    for (unsigned i = 3; i < argc; ++i) {
        if (!number(i, 5999, &hz) || !synth_note(&s, hz)) { return 2; }
    }
    struct audio_client client;
    bool ok = audio_client_open(&client, &(struct audio_format){s.rate, 1, 70}, s.length);
    while (ok && s.frame < s.length) {
        int16_t pcm[AUDIO_BLOCK_FRAMES];
        unsigned n = s.length - s.frame;
        if (n > AUDIO_BLOCK_FRAMES) { n = AUDIO_BLOCK_FRAMES; }
        synth_render(&s, pcm, n);
        ok = audio_client_write(&client, pcm, n);
    }
    return audio_client_close(&client, ok) && ok ? 0 : 1;
}
int app_main(void)
{
    char mode[12], path[256];
    int64_t argc = uos_argc();
    int result = 2;
    if (argc >= 2 && uos_arg(1, mode, sizeof(mode)) > 0) {
        if (argc == 3 && !strcmp(mode, "play") && uos_arg(2, path, sizeof(path)) > 0) {
            result = play(path) ? 0 : 1;
        } else {
            result = generate(mode, (unsigned)argc);
        }
    }
    if (!result) {
        uos_puts("usynth: stream drained\n");
    } else if (result == 1) {
        uos_puts("usynth: invalid audio or audio service unavailable\n");
    } else {
        uos_puts("Usage: usynth play IMA.WAV | usynth fm|sine|triangle|saw|square MS HZ [HZ ...]\n");
    }
    return result;
}
