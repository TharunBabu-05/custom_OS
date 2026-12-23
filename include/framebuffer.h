#ifndef OS_FRAMEBUFFER_H
#define OS_FRAMEBUFFER_H
#include "memory.h"

enum fb_format { FB_RGB565, FB_XRGB8888, FB_ARGB8888, FB_XBGR8888, FB_ABGR8888 };
static inline uint32_t fb_pixel_color(enum fb_format format, uint32_t rgb)
{
    if (format == FB_RGB565) { return ((rgb >> 8) & 0xf800) | ((rgb >> 5) & 0x07e0) | ((rgb >> 3) & 0x001f); }
    if (format == FB_XBGR8888 || format == FB_ABGR8888) {
        rgb = ((rgb & 0xff) << 16) | (rgb & 0xff00) | ((rgb >> 16) & 0xff);
    }
    return 0xff000000 | rgb;
}
enum fb_result { FB_ABSENT, FB_HANDOFF, FB_GEOMETRY, FB_MEMORY, FB_READY };
struct fb_mode {
    uint64_t base, size;
    uint32_t width, height, stride;
    enum fb_format format;
};
typedef uint32_t fb_cell;
#define FB_CELL_CODEPOINT 0x1fffffu
struct fb_terminal {
    struct fb_mode mode;
    volatile unsigned char *pixels;
    fb_cell *cells;
    unsigned columns, rows, x, y, top, glyph_width, glyph_height, saved_x, saved_y;
    uint32_t codepoint;
    unsigned utf8_left;
    unsigned foreground, background;
    bool bright, reverse;
    bool wrap;
    enum { FB_TEXT, FB_ESC, FB_CSI } escape;
    unsigned arguments[8], argument;
    bool ignore_csi, private_csi, mouse_click, mouse_sgr;
    void (*damage)(void *, unsigned, unsigned, unsigned, unsigned);
    void *damage_context;
};

bool fb_mode_valid(const struct fb_mode *);
const char *fb_format_name(enum fb_format);
enum fb_result fb_discover(const void *dtb, size_t bytes, struct fb_mode *);
bool fb_claim(const struct fb_mode *, struct memory_map *, bool pi5);
size_t fb_terminal_cells(const struct fb_mode *);
bool fb_terminal_attach(
    struct fb_terminal *, const struct fb_mode *, volatile void *pixels, fb_cell *cells, size_t capacity);
bool fb_terminal_font(struct fb_terminal *, unsigned scale, size_t capacity);
void fb_terminal_pattern(struct fb_terminal *);
void fb_terminal_clear(struct fb_terminal *);
void fb_terminal_repaint(struct fb_terminal *);
void fb_terminal_putc(struct fb_terminal *, char);
uint32_t fb_terminal_codepoint(const struct fb_terminal *, unsigned x, unsigned y);
void framebuffer_boot_init(const void *dtb, size_t bytes, struct memory_map *);
bool framebuffer_command(const char *);
void framebuffer_console_putc(char);
void framebuffer_console_vt_putc(unsigned, char);
void framebuffer_console_vt_clear(unsigned);
bool framebuffer_console_vts_start(void);
void framebuffer_console_vts_select(unsigned);
void framebuffer_console_vts_stop(void);
void framebuffer_console_clear(void);
bool framebuffer_console_size(unsigned *columns, unsigned *rows);
void framebuffer_console_clear_outputs(void);
bool framebuffer_console_start(void);
bool framebuffer_device_mode(struct fb_mode *);
bool framebuffer_external_mode(const struct fb_mode *);
void framebuffer_present(void);
void framebuffer_service(void);
bool qemu_ramfb_init(const void *, size_t, struct memory_map *, struct fb_mode *);
bool framebuffer_qemu_ramfb(void);
void framebuffer_console_refresh(void);
#endif
