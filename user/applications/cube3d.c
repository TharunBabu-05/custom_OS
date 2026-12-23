
#include "desktop_canvas.h"
#include "gfx3d.h"
#include "native_dev.h"

int app_main(void)
{
    unsigned frames = 96;
    if (uos_argc() == 2) {
        char value[8], *end;
        if (uos_arg(1, value, sizeof(value)) <= 0) { return 2; }
        long n = strtol(value, &end, 10);
        if (*end || n < 1 || n > 180) { return 2; }
        frames = (unsigned)n;
    } else if (uos_argc() != 1) {
        return 2;
    }
    int64_t out = uos_nfd_open("/dev/canvas", UOS_WRITE | UOS_CLOEXEC);
    if (out < 0) {
        uos_puts("cube3d: start the QEMU desktop first\n");
        return 1;
    }
    int64_t mapped = uos_mmap(NULL, 2 * CANVAS_BYTES, UOS_READ | UOS_WRITE, UOS_MAP_ANON | UOS_MAP_PRIVATE, 0, 0);
    uint32_t *pixels = mapped < 0 ? NULL : (void *)(uintptr_t)mapped;
    bool ok = pixels && !uos_ioctl((unsigned)out, UOS_IOCTL_CANVAS_BEGIN, NULL, 0);
    struct gfx3d_surface scene = {
        pixels, pixels ? pixels + CANVAS_BYTES / 4 : NULL, CANVAS_WIDTH, CANVAS_HEIGHT, CANVAS_WIDTH};
    const unsigned char *image = (const unsigned char *)pixels;
    for (unsigned frame = 0; frame < frames && ok; ++frame) {
        gfx3d_cube(&scene, 76 + frame * 13);
        ok = !uos_nfd_seek((unsigned)out, 0, UOS_SEEK_SET);
        for (size_t at = 0; at < CANVAS_BYTES && ok;) {
            size_t count = CANVAS_BYTES - at;
            if (count > 512) { count = 512; }
            int64_t wrote = uos_nfd_write((unsigned)out, image + at, count);
            if (wrote <= 0 || (uint64_t)wrote > count) {
                ok = false;
            } else {
                at += (size_t)wrote;
            }
        }
        if (ok) { ok = !uos_ioctl((unsigned)out, UOS_IOCTL_CANVAS_PRESENT, NULL, 0); }
        if (ok && frame + 1 < frames) { ok = !uos_sleep_ms(33); }
    }
    if (pixels && uos_munmap(pixels, 2 * CANVAS_BYTES)) { ok = false; }
    (void)uos_nfd_close((unsigned)out);
    if (ok) {
        printf("cube3d: presented %u frames\n", frames);
    } else {
        uos_puts("cube3d: could not present a complete frame\n");
    }
    return ok ? 0 : 1;
}
