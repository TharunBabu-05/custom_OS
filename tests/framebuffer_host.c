#include "framebuffer.h"
#include "mmu.h"
#include "host_assert.h"
#include <stdio.h>
#include <string.h>

static void discovery(const char *path, enum fb_result expected)
{
    static unsigned char dtb[2 * 1024 * 1024];
    FILE *file = fopen(path, "rb");
    assert(file);
    size_t bytes = fread(dtb, 1, sizeof(dtb), file);
    assert(bytes > 40 && fgetc(file) == EOF && !ferror(file));
    assert(!fclose(file));
    struct memory_map map;
    struct fb_mode mode = {0};
    assert(fdt_read_memory(dtb, bytes, &map));
    assert(fb_discover(dtb, bytes, &mode) == expected);
    if (expected != FB_READY) {
        assert(!mode.size && !map.framebuffer.size);
        return;
    }
    assert(mode.base == 0x46000000 && mode.width == 320 && mode.height == 192 && mode.stride == 1288);
    assert(fb_claim(&mode, &map, false) && map.framebuffer.base == mode.base && map.framebuffer.size == 249856);
    assert(!fb_claim(&mode, &map, false)); /* Repeated claim retains the initial reservation. */
    struct fb_mode unchanged = {.width = 7};
    assert(fb_discover(dtb, 39, &unchanged) == FB_HANDOFF && unchanged.width == 7);
}

static void pi_firmware_gap(void)
{
    const struct fb_mode mode = {0x3f800000, 3840 * 1080, 1920, 1080, 3840, FB_RGB565};
    struct memory_map map = {.ram = {{0, 0x3f800000}, {0x40000000, 0xc0000000}}, .ram_count = 2};
    assert(memory_reserve(&map, 0, 0x40000000, "dynamic reservation window (conservative)"));
    assert(!fb_claim(&mode, &map, false));
    struct memory_map conflict = map;
    assert(memory_reserve(&conflict, mode.base + PAGE_SIZE, PAGE_SIZE, "DTB"));
    assert(!fb_claim(&mode, &conflict, true));
    assert(fb_claim(&mode, &map, true));
    assert(map.reserved_count == 2);
    struct mmu_layout layout = {
        .text_start = 0x80000,
        .text_end = 0x82000,
        .rodata_end = 0x84000,
        .kernel_end = 0x111000,
        .guard = 0x100000,
        .stack_bottom = 0x101000,
        .stack_top = 0x111000,
        .tables = 0x85000,
        .dtb = 0x200000,
        .dtb_bytes = 0x10000};
    struct mmu_plan plan;
    static struct mmu_tables tables;
    struct mmu_translation pixel;
    assert(mmu_plan_make(&map, MMU_PI5, &layout, &plan) == MMU_OK);
    assert(mmu_tables_build(&tables, layout.tables, &plan) == MMU_OK);
    assert(mmu_lookup(&tables, mode.base, &pixel) && pixel.physical == mode.base && pixel.kind == MMU_RW);
    assert(!mmu_lookup(&tables, mode.base + map.framebuffer.size, &pixel));
    struct fb_mode bad = mode;
    bad.base -= PAGE_SIZE;
    assert(!fb_claim(&bad, &conflict, true));
    bad.base = 0x41000000;
    assert(!fb_claim(&bad, &conflict, true));
}

static uint32_t pixel_at(const unsigned char *pixels, unsigned stride, unsigned x, unsigned y, unsigned bytes)
{
    uint32_t pixel = 0;
    memcpy(&pixel, pixels + y * stride + x * bytes, bytes);
    return pixel;
}

static void render(enum fb_format format, uint32_t red, uint32_t green, uint32_t blue, uint32_t white)
{
    _Alignas(4) unsigned char data[3352];
    memset(data, 0xa5, sizeof(data));
    unsigned char *pixels = data + 8;
    unsigned bytes = format == FB_RGB565 ? 2 : 4;
    const unsigned stride = 24 * bytes + 8;
    struct fb_mode mode = {0x46000000, stride * 32, 24, 32, stride, format};
    struct fb_terminal terminal;
    fb_cell cells[6];
    assert(fb_terminal_cells(&mode) == 6);
    assert(!fb_terminal_attach(&terminal, &mode, pixels + 1, cells, 6));
    assert(!fb_terminal_attach(&terminal, &mode, pixels, cells, 5));
    assert(fb_terminal_attach(&terminal, &mode, pixels, cells, 6));
    fb_terminal_pattern(&terminal);
    assert(pixel_at(pixels, stride, 0, 0, bytes) == red);
    assert(pixel_at(pixels, stride, 7, 1, bytes) == green);
    assert(pixel_at(pixels, stride, 13, 2, bytes) == blue);
    assert(pixel_at(pixels, stride, 23, 15, bytes) == white);
    fb_terminal_clear(&terminal);
    fb_terminal_putc(&terminal, 'A');
    assert(pixel_at(pixels, stride, 2, 0, bytes) == white);
    fb_terminal_putc(&terminal, '\n');
    fb_terminal_putc(&terminal, 'B');
    unsigned char last[32];
    memcpy(last, pixels + stride * 16, 8 * bytes);
    /* A dirty tile must be rendered from cells even if scanout was changed. */
    memset(pixels + stride * 16, 0xa5, 8 * bytes);
    fb_terminal_putc(&terminal, '\n');
    assert(!memcmp(last, pixels, 8 * bytes) && terminal.x == 0 && terminal.y == 1);
    fb_terminal_putc(&terminal, 'A');
    fb_terminal_putc(&terminal, 'B');
    fb_terminal_putc(&terminal, 'C');
    assert(terminal.wrap && terminal.x == 2);
    fb_terminal_putc(&terminal, '\b');
    assert(!terminal.wrap && terminal.x == 2);
    fb_terminal_putc(&terminal, '\r');
    assert(terminal.x == 0);
    fb_terminal_putc(&terminal, '\t');
    assert(terminal.x == 1 && terminal.y == 1);
    for (unsigned y = 0; y < 32; ++y) {
        for (unsigned x = 24 * bytes; x < stride; ++x) { assert(pixels[y * stride + x] == 0xa5); }
    }
    for (unsigned i = 0; i < 8; ++i) { assert(data[i] == 0xa5 && pixels[mode.size + i] == 0xa5); }
    mode.stride = 24 * bytes - 4;
    assert(!fb_mode_valid(&mode));
    mode.stride = stride;
    --mode.size;
    assert(!fb_mode_valid(&mode));
}

static void puts_terminal(struct fb_terminal *terminal, const char *text)
{
    while (*text) { fb_terminal_putc(terminal, *text++); }
}

static void ansi(void)
{
    const struct fb_mode native = {0x46000000, 7680 * 1080, 1920, 1080, 7680, FB_XRGB8888};
    assert(fb_terminal_cells(&native) == 240 * 67);
    const struct fb_mode uhd = {0x46000000, 15360 * 2160, 3840, 2160, 15360, FB_XRGB8888};
    assert(fb_terminal_cells(&uhd) == 480 * 135);

    static _Alignas(4) unsigned char pixels[24 * 4 * 48];
    struct fb_mode mode = {0x46000000, sizeof(pixels), 24, 48, 24 * 4, FB_XRGB8888};
    struct fb_terminal terminal;
    fb_cell cells[9];
    assert(fb_terminal_attach(&terminal, &mode, pixels, cells, 9));
    fb_terminal_clear(&terminal);
    puts_terminal(&terminal, "\033[2;2H\033[1;31;44mA\033[s\033[3;1H\033[0mB\033[uC");
    assert(
        (cells[4] & FB_CELL_CODEPOINT) == 'A' && (cells[5] & FB_CELL_CODEPOINT) == 'C' &&
        (cells[6] & FB_CELL_CODEPOINT) == 'B');
    assert(
        pixel_at(pixels, mode.stride, 10, 16, 4) == 0xffff5555 &&
        pixel_at(pixels, mode.stride, 8, 16, 4) == 0xff0000aa);
    puts_terminal(&terminal, "\033[2K");
    for (unsigned i = 3; i < 6; ++i) { assert((cells[i] & FB_CELL_CODEPOINT) == ' '); }
    assert((cells[6] & FB_CELL_CODEPOINT) == 'B' && terminal.x == 2 && terminal.y == 1 && !terminal.wrap);
    puts_terminal(&terminal, "\033[999999999;1H\033[?25l\033[0;1;2;3;4;5;6;7;8m\033[38;2;255;0;0mA");
    assert((cells[6] & FB_CELL_CODEPOINT) == 'A' && (cells[6] >> 21) == 15);
    puts_terminal(&terminal, "\033[1D\033[0J");
    assert((cells[6] & FB_CELL_CODEPOINT) == ' ' && terminal.x == 0 && terminal.y == 2);
    puts_terminal(&terminal, "\033[HAA\033[2J");
    for (unsigned i = 0; i < 9; ++i) { assert((cells[i] & FB_CELL_CODEPOINT) == ' '); }
    unsigned char saved[sizeof(pixels)];
    memcpy(saved, pixels, sizeof(saved));
    struct fb_terminal inactive;
    fb_cell second[9];
    assert(fb_terminal_attach(&inactive, &mode, pixels, second, 9));
    inactive.pixels = NULL;
    fb_terminal_clear(&inactive);
    puts_terminal(&inactive, "\033[2;1H\033[92mA");
    assert(!memcmp(saved, pixels, sizeof(saved)) && (second[3] & FB_CELL_CODEPOINT) == 'A');
    inactive.pixels = pixels;
    fb_terminal_repaint(&inactive);
    assert(pixel_at(pixels, mode.stride, 2, 16, 4) == 0xff55ff55);
    fb_terminal_repaint(&terminal);
    assert(!memcmp(saved, pixels, sizeof(saved)));
}

static void unicode(void)
{
    static _Alignas(4) unsigned char pixels[32 * 4 * 64];
    struct fb_mode mode = {0x46000000, sizeof(pixels), 32, 64, 32 * 4, FB_XRGB8888};
    struct fb_terminal terminal;
    fb_cell cells[16];
    assert(fb_terminal_attach(&terminal, &mode, pixels, cells, 16));
    fb_terminal_clear(&terminal);
    puts_terminal(&terminal, "\xe2\x94\x8c\xe2\x94\x80\xe2\x94\x90\xf0\x9f\x8c\x8d");
    assert(
        (cells[0] & FB_CELL_CODEPOINT) == 0x250c && (cells[1] & FB_CELL_CODEPOINT) == 0x2500 &&
        (cells[2] & FB_CELL_CODEPOINT) == 0x2510 && (cells[3] & FB_CELL_CODEPOINT) == 0x1f30d);
    assert(pixel_at(pixels, mode.stride, 12, 8, 4) == 0xff7f7f7f);
    puts_terminal(
        &terminal,
        "\n\xed\xa0\x80"
        "A");
    assert((cells[4] & FB_CELL_CODEPOINT) == 0xfffd && (cells[7] & FB_CELL_CODEPOINT) == 'A');
    assert(fb_terminal_font(&terminal, 2, 16) && terminal.columns == 2 && terminal.rows == 2);
    puts_terminal(
        &terminal,
        "\xe2\x94\x80"
        "A");
    assert((cells[0] & FB_CELL_CODEPOINT) == 0x2500 && (cells[1] & FB_CELL_CODEPOINT) == 'A');
    assert(pixel_at(pixels, mode.stride, 12, 16, 4) == 0xffffffff);
}

int main(int argc, char **argv)
{
    assert(argc == 4);
    discovery(argv[1], FB_ABSENT);
    discovery(argv[2], FB_READY);
    discovery(argv[3], FB_GEOMETRY);
    pi_firmware_gap();
    render(FB_RGB565, 0xf800, 0x07e0, 0x001f, 0xffff);
    render(FB_ARGB8888, 0xffff0000, 0xff00ff00, 0xff0000ff, 0xffffffff);
    render(FB_XBGR8888, 0xff0000ff, 0xff00ff00, 0xffff0000, 0xffffffff);
    ansi();
    unicode();
    puts("PASS: framebuffer geometry, guarded rendering, shadow scroll, ANSI cursor, color and erase.");
    return 0;
}
