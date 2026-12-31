
#ifndef OUROS_UI_H
#define OUROS_UI_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct ui_rect {
    int x, y, w, h;
};
enum { UI_DAMAGE_MAX = 12 };
struct ui_damage {
    struct ui_rect area[UI_DAMAGE_MAX];
    unsigned count;
};
enum { UI_TILE_SIZE = 64, UI_TILE_COLUMNS = 64, UI_TILE_ROWS = 34 };
struct ui_tiles {
    uint64_t rows[UI_TILE_ROWS];
};
struct ui {
    struct ui_rect clip;
    void (*fill)(struct ui_rect, uint32_t, unsigned);
    void (*text)(int, int, const char *);
};
struct ui_textbox {
    char *text;
    size_t capacity, caret, view;
};
enum { UI_BACKSPACE = 8, UI_DELETE = 127, UI_LEFT = 256, UI_RIGHT, UI_HOME, UI_END, UI_UP, UI_DOWN, UI_BACKTAB };

struct ui_rect ui_intersect(struct ui_rect, struct ui_rect);
bool ui_contains(struct ui_rect, int, int);
unsigned
ui_damage_visible(struct ui_damage *, struct ui_rect bounds, struct ui_rect area, const struct ui_rect *, unsigned);
void ui_damage_add(struct ui_damage *, struct ui_rect bounds, struct ui_rect);
bool ui_tiles_mark(struct ui_tiles *, struct ui_rect bounds, struct ui_rect);
bool ui_tiles_take(struct ui_tiles *, struct ui_rect bounds, struct ui_rect *);
uint32_t ui_over(uint32_t old, uint32_t rgb, unsigned alpha);
void ui_box(const struct ui *, struct ui_rect, uint32_t, unsigned);
bool ui_button(const struct ui *, struct ui_rect, const char *, bool, int, int);
void ui_label(const struct ui *, int, int, const char *, unsigned);
unsigned ui_menu(const struct ui *, struct ui_rect, const char *const *, unsigned, unsigned, int, int);
void ui_textbox_draw(const struct ui *, struct ui_rect, struct ui_textbox *, bool);
bool ui_textbox_key(struct ui_textbox *, int);
void ui_scrollbar(const struct ui *, struct ui_rect, unsigned, unsigned, unsigned);
unsigned ui_scroll_to(struct ui_rect, int y, unsigned total, unsigned visible);
bool ui_dialog(const struct ui *, struct ui_rect, const char *title, const char *message, int x, int y);

enum ui_widget_kind { UI_WIDGET_BUTTON, UI_WIDGET_INPUT, UI_WIDGET_SCROLL, UI_WIDGET_MENU, UI_WIDGET_DOCK };
struct ui_widget {
    struct ui_rect bounds;
    enum ui_widget_kind kind;
    const char *label;
    struct ui_textbox *input;
    const char *const *items;
    unsigned count, selected, total, visible;
};
struct ui_scene {
    struct ui_widget *widgets;
    unsigned count, focus, pressed;
    bool pointer_down;
};
/* Equal-sized boxes, with the remaining pixels assigned to the first boxes.
 * Returns false for invalid geometry and leaves widget bounds intact. */
bool ui_scene_layout(struct ui_scene *, struct ui_rect bounds, unsigned gap, bool vertical);
void ui_scene_init(struct ui_scene *, struct ui_widget *, unsigned);
void ui_scene_draw(const struct ui_scene *, const struct ui *);
/* Return the activated widget index, or count if the event only changed focus/state. */
unsigned ui_scene_pointer(struct ui_scene *, int x, int y, bool down);
bool ui_scene_key(struct ui_scene *, int key);
unsigned ui_scene_activate(const struct ui_scene *, int key);

enum { UI_TERM_COLUMNS = 8, UI_TERM_ROWS = 4, UI_TERM_CELL_BYTES = 12 };
struct ui_term_cell {
    unsigned char text[UI_TERM_CELL_BYTES];
    uint8_t bytes, width;
};
struct ui_terminal {
    struct ui_term_cell cells[UI_TERM_ROWS][UI_TERM_COLUMNS];
    unsigned row, column, escape, pending, expected;
    unsigned char sequence[4];
};
void ui_terminal_feed(struct ui_terminal *, const unsigned char *, size_t);
size_t ui_terminal_line(const struct ui_terminal *, unsigned row, char *, size_t);

void ui_utf8_glyph(const unsigned char *, size_t, uint8_t glyph[8]);
void ui_text565(
    uint16_t *, unsigned width, unsigned height, unsigned stride, unsigned x, unsigned y, const char *, uint16_t,
    unsigned size);
#endif
