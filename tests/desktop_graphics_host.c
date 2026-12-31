
#include "gfx3d.h"
#include "ui.h"
#include "desktop_clipboard.h"
#include "vector_path.h"
#include <assert.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>

enum { WIDTH = 64, HEIGHT = 64, STRIDE = 70 };
static uint32_t pixels[HEIGHT * STRIDE], depth[HEIGHT * STRIDE], previous[HEIGHT * STRIDE];

static void fill(struct ui_rect r, uint32_t rgb, unsigned alpha)
{
    assert(r.x >= 0 && r.y >= 0 && r.x + r.w <= WIDTH && r.y + r.h <= HEIGHT);
    for (int y = r.y; y < r.y + r.h; ++y) {
        for (int x = r.x; x < r.x + r.w; ++x) {
            unsigned at = (unsigned)y * STRIDE + (unsigned)x;
            pixels[at] = ui_over(pixels[at], rgb, alpha);
        }
    }
}

static void graphics(void)
{
    const struct gfx3d_surface s = {pixels, depth, WIDTH, HEIGHT, STRIDE};
    memset(pixels, 0xa5, sizeof(pixels));
    gfx3d_clear(&s, 0xff000000);
    uint32_t tiles[] = {0xffee3010, 0xffee9040, 0xffee5020, 0xffeeeeee};
    struct gfx3d_texture rgba = {tiles, 2, 2};
    struct gfx3d_vertex a = {-4 * 256, -4 * 256, 128, 0, 0, 255}, b = {56 * 256, 3 * 256, 128, 65535, 0, 90},
                        c = {8 * 256, 55 * 256, 128, 0, 65535, 218};
    gfx3d_triangle(&s, a, b, c, &rgba);
    assert(pixels[12 * STRIDE + 12] != pixels[12 * STRIDE + 30] && depth[12 * STRIDE + 12] == 128u * 65536);
    memcpy(previous, pixels, sizeof(previous));
    a.depth = b.depth = c.depth = 64;
    tiles[0] = tiles[1] = tiles[2] = tiles[3] = 0xff00ff00;
    gfx3d_triangle(&s, a, c, b, &rgba);
    assert(!memcmp(previous, pixels, sizeof(previous)));
    a.depth = b.depth = c.depth = 300;
    gfx3d_triangle(&s, a, b, c, &rgba);
    assert((pixels[12 * STRIDE + 12] & 0x00ff00) > 0 && !(pixels[12 * STRIDE + 12] & 0xff00ff));
    gfx3d_clear(&s, 0xff000000);
    tiles[0] = 0xff0000ff;
    tiles[1] = 0xffff0000;
    rgba.height = 1;
    a = (struct gfx3d_vertex){0, 0, 100, 0, 0, 255};
    b = (struct gfx3d_vertex){16 * 256, 0, 400, 65535, 0, 255};
    c = (struct gfx3d_vertex){0, 16 * 256, 100, 0, 0, 255};
    gfx3d_triangle(&s, a, b, c, &rgba);
    /* Affine U at this sample is below one half. Perspective U crosses it. */
    assert(pixels[3 * STRIDE + 5] == tiles[1]);
    gfx3d_cube(&s, 72);
    memcpy(previous, pixels, sizeof(previous));
    gfx3d_cube(&s, 189);
    assert(memcmp(previous, pixels, sizeof(previous)));
    for (unsigned y = 0; y < HEIGHT; ++y) {
        for (unsigned x = WIDTH; x < STRIDE; ++x) { assert(pixels[y * STRIDE + x] == 0xa5a5a5a5); }
    }
}

static void vectors(void)
{
    memset(pixels, 0, sizeof(pixels));
    struct ui ui = {{8, 8, 48, 48}, fill, NULL};
    assert(vector_svg_path(
        &ui, (struct ui_rect){0, 0, 64, 64},
        "M24,118 Q32,14 124,13 C189,1 247,65 246,130 Q242,247 127,246 Q11,240 24,118 Z "
        "M79,79 L177,79 177,177 79,177 Z",
        0xffffff));
    unsigned partial = 0, covered = 0;
    for (unsigned y = 0; y < HEIGHT; ++y) {
        for (unsigned x = 0; x < WIDTH; ++x) {
            uint32_t p = pixels[y * STRIDE + x] & 0xffffff;
            if (!ui_contains(ui.clip, (int)x, (int)y)) { assert(!p); }
            partial += p && p != 0xffffff;
            covered += p == 0xffffff;
        }
    }
    assert(partial > 10 && covered > 150 && !pixels[32 * STRIDE + 32]);
    assert(!vector_svg_path(&ui, (struct ui_rect){2, 2, 60, 60}, "M20,21 C100,30 20", 0xcccccc));
    assert(!vector_svg_path(&ui, (struct ui_rect){2, 2, 60, 60}, "M99999999999999,0 20,20", 0xcccccc));
    assert(ui_over(0xff000000, 0xff0000, 128) == 0xff800000);
}

static void widgets(void)
{
    struct ui_damage dirty = {0};
    struct ui_rect bounds = {0, 0, 64, 64};
    ui_damage_add(&dirty, bounds, (struct ui_rect){-12, -10, 24, 24});
    ui_damage_add(&dirty, bounds, (struct ui_rect){8, 8, 12, 19});
    ui_damage_add(&dirty, bounds, (struct ui_rect){36, 36, 5, 5});
    assert(dirty.count == 2 && dirty.area[0].x == 0 && dirty.area[0].h == 27 && dirty.area[0].w == 20);
    struct ui_tiles tiles = {0};
    struct ui_rect screen = {0, 0, 4096, 2160}, tile;
    assert(ui_tiles_mark(&tiles, screen, (struct ui_rect){-1, -1, 66, 66}));
    assert(ui_tiles_mark(&tiles, screen, (struct ui_rect){4095, 2159, 2, 2}));
    assert(ui_tiles_take(&tiles, screen, &tile) && tile.x == 0 && tile.y == 0 && tile.w == 128 && tile.h == 128);
    assert(ui_tiles_take(&tiles, screen, &tile) && tile.x == 4032 && tile.y == 2112 && tile.w == 64 && tile.h == 48);
    assert(!ui_tiles_take(&tiles, screen, &tile));
    assert(ui_tiles_mark(&tiles, screen, screen) && ui_tiles_take(&tiles, screen, &tile));
    assert(tile.x == 0 && tile.y == 0 && tile.w == 4096 && tile.h == 2160 && !ui_tiles_take(&tiles, screen, &tile));
    assert(ui_dialog(NULL, (struct ui_rect){10, 20, 264, 82}, NULL, NULL, 210, 75));
    assert(!ui_dialog(NULL, (struct ui_rect){10, 20, 264, 82}, NULL, NULL, 180, 75));
    char data[12] = "raster";
    struct ui_textbox box = {data, sizeof(data), 6, 0};
    assert(ui_textbox_key(&box, UI_HOME) && ui_textbox_key(&box, 'X') && ui_textbox_key(&box, UI_DELETE));
    assert(!strcmp(data, "Xaster") && box.caret == 1);
    assert(ui_textbox_key(&box, UI_BACKSPACE) && !strcmp(data, "aster"));
    assert(ui_scroll_to((struct ui_rect){0, 0, 12, 200}, 100, 50, 10) == 20);
    static const char *const labels[] = {"A", "B", "C"};
    assert(ui_menu(NULL, (struct ui_rect){0, 0, 60, 15}, labels, 3, 0, 29, 10) == 1);
    struct ui_widget controls[] = {
        {.bounds = {0, 0, 60, 15}, .kind = UI_WIDGET_MENU, .items = labels, .count = 3},
        {.bounds = {0, 16, 60, 16}, .kind = UI_WIDGET_INPUT, .input = &box},
        {.bounds = {60, 0, 4, 64}, .kind = UI_WIDGET_SCROLL, .total = 100, .visible = 20}};
    struct ui_scene scene;
    ui_scene_init(&scene, controls, 3);
    assert(ui_scene_pointer(&scene, 29, 10, true) == 3);
    assert(ui_scene_pointer(&scene, 29, 10, false) == 0 && controls[0].selected == 1);
    assert(ui_scene_pointer(&scene, 2, 22, true) == 3);
    assert(ui_scene_pointer(&scene, 2, 22, false) == 1 && ui_scene_key(&scene, 'X'));
    assert(!strcmp(data, "Xaster") && ui_scene_key(&scene, '\t') && scene.focus == 2);
    assert(ui_scene_pointer(&scene, 61, 1, true) == 2);
    assert(ui_scene_pointer(&scene, 63, 63, true) == 2 && controls[2].selected == 80);
    assert(ui_scene_pointer(&scene, 0, 63, false) == 3);
    assert(ui_scene_layout(&scene, (struct ui_rect){2, 3, 12, 35}, 2, true));
    assert(controls[0].bounds.y == 3 && controls[0].bounds.h == 11);
    assert(controls[1].bounds.y == 16 && controls[1].bounds.h == 10);
    assert(controls[2].bounds.y == 28 && controls[2].bounds.h == 10);
    assert(!ui_scene_layout(&scene, (struct ui_rect){0, 0, 1, 4}, 2, true));
    scene.focus = 0;
    assert(ui_scene_key(&scene, UI_END) && controls[0].selected == 2);
    assert(ui_scene_key(&scene, UI_UP) && controls[0].selected == 1);
    assert(ui_scene_activate(&scene, '\n') == 0);
    assert(ui_scene_key(&scene, UI_BACKTAB) && scene.focus == 2);
    controls[1].bounds.h = 0;
    assert(ui_scene_key(&scene, UI_BACKTAB) && scene.focus == 0);
    uint16_t rgb[20][40] = {0};
    ui_text565(&rgb[0][0], 32, 20, 40, 1, 1, "Ill W", 0xffff, 16);
    ui_text565(&rgb[0][0], 32, 20, 40, 30, 18, "W", 0xffff, 32);
    unsigned partial = 0, full = 0;
    for (unsigned y = 0; y < 20; ++y) {
        for (unsigned x = 0; x < 40; ++x) {
            if (x >= 32 || !y || !x) { assert(!rgb[y][x]); }
            full += rgb[y][x] == 0xffff;
            partial += rgb[y][x] && rgb[y][x] != 0xffff;
        }
    }
    assert(partial > 10 && full > 10);
}

static void boundary_geometry(void)
{
    struct ui_rect extreme = {INT_MAX - 2, INT_MAX - 2, 10, 10};
    struct ui_rect clipped = ui_intersect(extreme, (struct ui_rect){INT_MIN, INT_MIN, 1, 1});
    assert(!clipped.w && !clipped.h);
    assert(ui_contains(extreme, INT_MAX - 1, INT_MAX - 1));
    assert(!ui_contains((struct ui_rect){INT_MIN, 0, -1, 10}, INT_MIN, 0));
    struct ui_tiles tiles = {0};
    struct ui_rect tile;
    assert(!ui_tiles_mark(&tiles, extreme, extreme));
    assert(ui_tiles_mark(&tiles, (struct ui_rect){0, 0, 4096, 2160}, (struct ui_rect){4000, 0, 32, 64}));
    assert(ui_tiles_mark(&tiles, (struct ui_rect){0, 0, 4096, 2160}, (struct ui_rect){0, 2048, 64, 64}));
    assert(!ui_tiles_take(&tiles, (struct ui_rect){0, 0, 64, 64}, &tile));
    assert(!ui_tiles_take(&tiles, (struct ui_rect){0, 0, 4096, 2160}, &tile));
    assert(ui_scroll_to((struct ui_rect){0, INT_MIN, 12, 200}, INT_MAX, 50, 10) == 40);
    assert(ui_scroll_to((struct ui_rect){0, INT_MAX, 12, 200}, INT_MIN, 50, 10) == 0);
    assert(ui_menu(NULL, (struct ui_rect){0, 0, -1, 10}, NULL, 2, 0, 0, 0) == 2);
    const char *const labels[] = {"A", "B"};
    assert(ui_menu(NULL, (struct ui_rect){0, 0, 2, 10}, labels, 2, 0, 1, 0) == 1);
    struct ui ui = {{0, 0, 64, 64}, fill, NULL};
    assert(!vector_svg_path(&ui, (struct ui_rect){100, 100, 64, 64}, "L40,40", 0xffffff));
    gfx3d_clear(NULL, 0);
    gfx3d_cube(NULL, 0);
    puts("PASS: extreme rectangle coordinates, tile bounds, widget geometry and offscreen path validation.");
}

static void text_and_occlusion(void)
{
    const unsigned char text[] = "e\xcc\x81 \xce\xbb \xe4\xb8\xad\r\n";
    size_t length = sizeof(text) - 1;
    assert(utf8_text(text, length) && utf8_columns(text, 0, length) == 6);
    assert(utf8_next(text, length, 0) == 3 && utf8_previous(text, 3) == 0);
    assert(utf8_previous(text, length) == length - 2);
    const unsigned char invalid[][4] = {{0xc0, 0xaf}, {0xed, 0xa0, 0x80}, {0xf4, 0x90, 0x80, 0x80}, {0xe2, 0x82}};
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(*invalid); ++i) {
        assert(!utf8_text(invalid[i], sizeof(invalid[i])));
    }
    char line[16] = "e\xcc\x81x";
    struct ui_textbox box = {line, sizeof(line), 0, 0};
    assert(ui_textbox_key(&box, UI_RIGHT) && box.caret == 3);
    assert(ui_textbox_key(&box, UI_BACKSPACE) && !strcmp(line, "x") && !box.caret);
    uint8_t composed[8], decomposed[8], fallback[8];
    ui_utf8_glyph((const unsigned char *)"\xc3\xa9", 2, composed);
    ui_utf8_glyph(text, 3, decomposed);
    ui_utf8_glyph(text + 7, 3, fallback);
    assert(!memcmp(composed, decomposed, 8) && fallback[0] == 0x7e);
    assert(clip_valid(CLIP_TEXT_UTF8, text, length));
    assert(clip_valid(CLIP_FILE_PATH, "/data/example.txt", 17));
    assert(!clip_valid(CLIP_FILE_PATH, "/data/../private", 16));
    assert(!clip_valid(CLIP_FILE_PATH, "/data/f\n", 8));
    assert(!clip_valid(99, "test", 4) && !clip_valid(CLIP_TEXT_UTF8, text, 512));
    struct ui_damage damage = {0};
    struct ui_rect bounds = {0, 0, 100, 80}, area = {5, 5, 70, 48}, cover = {25, 5, 30, 48};
    assert(!ui_damage_visible(&damage, bounds, area, &area, 1) && !damage.count);
    assert(ui_damage_visible(&damage, bounds, area, &cover, 1) == 1920 && damage.count == 2);
    assert(damage.area[0].h == 48 && damage.area[1].h == 48);
    for (unsigned i = 0; i < damage.count; ++i) { assert(!ui_intersect(damage.area[i], cover).w); }
    puts("PASS: UTF-8 validation, combining boundaries, font fallback, typed clipboard and occluded damage.");
}

static void terminal_text(void)
{
    struct ui_terminal terminal = {0};
    const unsigned char text[] = "e\xcc\x81\xce\xbb\xd0\x96\xe4\xb8\xad\xf0\x9f\x99\x82";
    for (size_t i = 0; i < sizeof(text) - 1; ++i) { ui_terminal_feed(&terminal, text + i, 1); }
    assert(terminal.row == 0 && terminal.column == 7);
    assert(terminal.cells[0][0].bytes == 3 && terminal.cells[0][3].width == 2 && terminal.cells[0][5].width == 2);
    char copied[UI_TERM_COLUMNS * UI_TERM_CELL_BYTES + 1];
    assert(ui_terminal_line(&terminal, 0, copied, sizeof(copied)) == sizeof(text) - 1);
    assert(!strcmp(copied, (const char *)text));
    assert(!ui_terminal_line(&terminal, 0, copied, 3) && !*copied);

    const unsigned char backspace[] = "\b";
    ui_terminal_feed(&terminal, backspace, sizeof(backspace) - 1);
    assert(terminal.column == 5 && !terminal.cells[0][5].bytes);
    const unsigned char wrap[] = "abc\xe4\xb8\xad";
    ui_terminal_feed(&terminal, wrap, sizeof(wrap) - 1);
    assert(terminal.row == 1 && terminal.column == 2 && terminal.cells[1][0].width == 2);
    const unsigned char recovery[] = "\rX\x1b[31m\xe2Y";
    ui_terminal_feed(&terminal, recovery, sizeof(recovery) - 1);
    assert(ui_terminal_line(&terminal, 1, copied, sizeof(copied)) == 5);
    assert(!strcmp(copied, "X\xef\xbf\xbdY"));
    puts("PASS: terminal streaming UTF-8, combining cells, double-width wrap, backspace and clipboard.");
}

int main(void)
{
    graphics();
    vectors();
    widgets();
    text_and_occlusion();
    terminal_text();
    boundary_geometry();
    puts("PASS: depth order, perspective texture interpolation, shading, clipped vector coverage and widgets.");
}
