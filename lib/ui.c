
#include "ui.h"
#include "utf8.h"
#include <limits.h>
#include "../drivers/display/font8x8.h"

static int low(int a, int b) { return a < b ? a : b; }
static int high(int a, int b) { return a > b ? a : b; }
static int edge(int origin, int extent)
{
    int64_t end = (int64_t)origin + high(0, extent);
    return end > INT_MAX ? INT_MAX : (int)end;
}
static int right(struct ui_rect a) { return edge(a.x, a.w); }
static int bottom(struct ui_rect a) { return edge(a.y, a.h); }
static int span(int start, int end)
{
    int64_t size = (int64_t)end - start;
    return size <= 0 ? 0 : size > INT_MAX ? INT_MAX : (int)size;
}

struct ui_rect ui_intersect(struct ui_rect a, struct ui_rect b)
{
    int x = high(a.x, b.x), y = high(a.y, b.y);
    return (struct ui_rect){x, y, span(x, low(right(a), right(b))), span(y, low(bottom(a), bottom(b)))};
}

bool ui_contains(struct ui_rect a, int x, int y) { return x >= a.x && y >= a.y && x < right(a) && y < bottom(a); }

static struct ui_rect unite(struct ui_rect a, struct ui_rect b)
{
    int x = low(a.x, b.x), y = low(a.y, b.y);
    return (struct ui_rect){x, y, span(x, high(right(a), right(b))), span(y, high(bottom(a), bottom(b)))};
}

static uint64_t tiles_mask(unsigned first, unsigned end)
{
    uint64_t upper = end == UI_TILE_COLUMNS ? UINT64_MAX : (UINT64_C(1) << end) - 1;
    return upper & (UINT64_MAX << first);
}

static bool tiles_supported(struct ui_rect bounds)
{
    return bounds.w > 0 && bounds.w <= UI_TILE_SIZE * UI_TILE_COLUMNS && bounds.h > 0 &&
        bounds.h <= UI_TILE_SIZE * UI_TILE_ROWS && bounds.x <= INT_MAX - bounds.w && bounds.y <= INT_MAX - bounds.h;
}

bool ui_tiles_mark(struct ui_tiles *tiles, struct ui_rect bounds, struct ui_rect area)
{
    if (!tiles_supported(bounds)) { return false; }
    area = ui_intersect(bounds, area);
    if (!area.w || !area.h) { return false; }
    unsigned first = (unsigned)(area.x - bounds.x) / UI_TILE_SIZE;
    unsigned end = (unsigned)(right(area) - bounds.x - 1) / UI_TILE_SIZE + 1;
    uint64_t mask = tiles_mask(first, end);
    unsigned top = (unsigned)(area.y - bounds.y) / UI_TILE_SIZE;
    unsigned last = (unsigned)(bottom(area) - bounds.y - 1) / UI_TILE_SIZE;
    for (unsigned y = top; y <= last; ++y) { tiles->rows[y] |= mask; }
    return true;
}

bool ui_tiles_take(struct ui_tiles *tiles, struct ui_rect bounds, struct ui_rect *out)
{
    if (!tiles_supported(bounds)) { return false; }
    unsigned rows = ((unsigned)bounds.h + UI_TILE_SIZE - 1) / UI_TILE_SIZE;
    unsigned columns = ((unsigned)bounds.w + UI_TILE_SIZE - 1) / UI_TILE_SIZE;
    uint64_t valid = tiles_mask(0, columns);
    for (unsigned y = 0; y < UI_TILE_ROWS; ++y) { tiles->rows[y] &= y < rows ? valid : 0; }
    for (unsigned y = 0; y < rows; ++y) {
        uint64_t bits = tiles->rows[y];
        if (!bits) { continue; }
        unsigned first = (unsigned)__builtin_ctzll(bits), end = first + 1;
        while (end < UI_TILE_COLUMNS && (bits & (UINT64_C(1) << end))) { ++end; }
        uint64_t mask = tiles_mask(first, end);
        unsigned last = y;
        do {
            tiles->rows[last++] &= ~mask;
        } while (last < rows && (tiles->rows[last] & mask) == mask);
        *out = ui_intersect(
            bounds,
            (struct ui_rect){
                bounds.x + (int)first * UI_TILE_SIZE, bounds.y + (int)y * UI_TILE_SIZE,
                (int)(end - first) * UI_TILE_SIZE, (int)(last - y) * UI_TILE_SIZE});
        return true;
    }
    return false;
}

unsigned ui_damage_visible(
    struct ui_damage *list, struct ui_rect bounds, struct ui_rect area, const struct ui_rect *covers, unsigned count)
{
    area = ui_intersect(bounds, area);
    unsigned visible = 0;
    for (int y = area.y; y < bottom(area); ++y) {
        for (int x = area.x; x < right(area);) {
            int skip = x, end = right(area);
            for (unsigned i = 0; i < count; ++i) {
                struct ui_rect cover = covers[i];
                if (y < cover.y || y >= bottom(cover) || right(cover) <= x) { continue; }
                if (cover.x <= x) {
                    skip = high(skip, right(cover));
                } else {
                    end = low(end, cover.x);
                }
            }
            if (skip > x) {
                x = skip;
                continue;
            }
            visible += (unsigned)(end - x);
            ui_damage_add(list, bounds, (struct ui_rect){x, y, end - x, 1});
            x = end;
        }
    }
    return visible;
}

void ui_damage_add(struct ui_damage *list, struct ui_rect bounds, struct ui_rect area)
{
    area = ui_intersect(area, bounds);
    if (!area.w || !area.h) { return; }
    for (unsigned i = 0; i < list->count;) {
        struct ui_rect current = list->area[i];
        struct ui_rect overlap = ui_intersect(current, area);
        bool horizontal =
            current.y == area.y && current.h == area.h && (right(current) == area.x || right(area) == current.x);
        bool vertical =
            current.x == area.x && current.w == area.w && (bottom(current) == area.y || bottom(area) == current.y);
        if ((!overlap.w || !overlap.h) && !horizontal && !vertical) {
            ++i;
            continue;
        }
        area = unite(area, current);
        list->area[i] = list->area[--list->count];
        i = 0;
    }
    if (list->count == UI_DAMAGE_MAX) {
        for (unsigned i = 0; i < list->count; ++i) { area = unite(area, list->area[i]); }
        list->count = 0;
    }
    list->area[list->count++] = area;
}

uint32_t ui_over(uint32_t old, uint32_t rgb, unsigned alpha)
{
    if (!alpha) { return old; }
    if (alpha >= 255) { return 0xff000000 | rgb; }
    unsigned back = 255 - alpha;
    uint32_t result = 0xff000000;
    for (unsigned shift = 0; shift < 24; shift += 8) {
        unsigned value = ((old >> shift & 255) * back + (rgb >> shift & 255) * alpha + 127) / 255;
        result |= value << shift;
    }
    return result;
}

void ui_box(const struct ui *ui, struct ui_rect r, uint32_t rgb, unsigned alpha)
{
    r = ui_intersect(r, ui->clip);
    if (r.w && r.h) { ui->fill(r, rgb, alpha); }
}

void ui_label(const struct ui *ui, int x, int y, const char *text, unsigned columns)
{
    char line[96];
    unsigned i = 0;
    const unsigned char *p = (const unsigned char *)text;
    size_t bytes = 0;
    while (bytes < sizeof(line) - 1 && p[bytes]) { ++bytes; }
    while (i < bytes && columns--) {
        uint32_t code;
        if (!utf8_decode(p + i, bytes - i, &code)) { break; }
        size_t next = utf8_next(p, bytes, i);
        for (; i < next; ++i) { line[i] = text[i]; }
    }
    line[i] = 0;
    if (i && (int64_t)y + 8 > ui->clip.y && y < bottom(ui->clip)) { ui->text(x, y, line); }
}

bool ui_button(const struct ui *ui, struct ui_rect r, const char *text, bool selected, int x, int y)
{
    if (ui) {
        ui_box(ui, r, selected ? 0x3266a2 : 0x29415a, 255);
        ui_box(ui, (struct ui_rect){r.x, r.y, r.w, 1}, 0x9fbbd7, 105);
        if (r.w > 16 && r.h >= 8) { ui_label(ui, r.x + 8, r.y + (r.h - 8) / 2, text, (unsigned)(r.w - 16) / 8); }
    }
    return ui_contains(r, x, y);
}

bool ui_dialog(const struct ui *ui, struct ui_rect r, const char *title, const char *message, int x, int y)
{
    if (r.w < 96 || r.h < 72) { return false; }
    if (ui) {
        ui_box(ui, r, 0x18273a, 255);
        ui_box(ui, (struct ui_rect){r.x, r.y, r.w, 23}, 0x26548a, 255);
        unsigned columns = (unsigned)(r.w - 24) / 8;
        ui_label(ui, r.x + 12, r.y + 8, title, columns);
        ui_label(ui, r.x + 12, r.y + 34, message, columns);
    }
    return ui_button(ui, (struct ui_rect){right(r) - 76, bottom(r) - 32, 64, 22}, "OK", true, x, y);
}

unsigned
ui_menu(const struct ui *ui, struct ui_rect r, const char *const *items, unsigned count, unsigned active, int x, int y)
{
    if (r.w <= 0 || r.h <= 0 || r.x > INT_MAX - r.w || !count || count > (unsigned)r.w) { return count; }
    for (unsigned i = 0; i < count; ++i) {
        int first = (int)((int64_t)r.w * i / count), last = (int)((int64_t)r.w * (i + 1) / count);
        int width = last - first;
        if (ui_button(
                ui, (struct ui_rect){r.x + first, r.y, width > 2 ? width - 2 : width, r.h}, items[i], i == active, x,
                y) &&
            !ui) {
            return i;
        }
    }
    return count;
}

static size_t length(const struct ui_textbox *box)
{
    size_t n = 0;
    while (n < box->capacity && box->text[n]) { ++n; }
    return n;
}

void ui_textbox_draw(const struct ui *ui, struct ui_rect r, struct ui_textbox *box, bool focus)
{
    if (r.w < 24 || r.h < 12) { return; }
    unsigned columns = (unsigned)(r.w - 16) / 8;
    size_t n = length(box);
    if (box->caret > n) { box->caret = n; }
    if (box->view > box->caret) { box->view = box->caret; }
    const unsigned char *text = (const unsigned char *)box->text;
    size_t visible = utf8_columns(text, box->view, box->caret);
    if (visible >= columns) {
        box->view = utf8_column(text, box->view, box->caret, visible - columns + 1);
        visible = columns - 1;
    }
    ui_box(ui, r, focus ? 0x609bdd : 0x4c657e, 255);
    ui_box(ui, (struct ui_rect){r.x + 1, r.y + 1, r.w - 2, r.h - 2}, 0x121d2b, 255);
    ui_label(ui, r.x + 8, r.y + (r.h - 8) / 2, box->text + box->view, columns);
    if (focus) {
        int caret = r.x + 8 + (int)visible * 8;
        ui_box(ui, (struct ui_rect){caret, r.y + r.h - 6, 7, 2}, 0xbadfff, 255);
    }
}

bool ui_textbox_key(struct ui_textbox *box, int key)
{
    size_t n = length(box);
    if (!box->capacity || n == box->capacity || box->caret > n) { return false; }
    switch (key) {
        case 21:
            box->text[0] = 0;
            box->caret = box->view = 0;
            return true;
        case UI_HOME: box->caret = 0; return true;
        case UI_END: box->caret = n; return true;
        case UI_LEFT: box->caret = utf8_previous((const unsigned char *)box->text, box->caret); return true;
        case UI_RIGHT: box->caret = utf8_next((const unsigned char *)box->text, n, box->caret); return true;
        case UI_BACKSPACE:
            if (!box->caret) { return false; }
            box->caret = utf8_previous((const unsigned char *)box->text, box->caret);
            /* fall through */
        case UI_DELETE: {
            if (box->caret == n) { return false; }
            size_t end = utf8_next((const unsigned char *)box->text, n, box->caret);
            for (size_t i = box->caret; end <= n; ++i, ++end) { box->text[i] = box->text[end]; }
            if (box->view > box->caret) { box->view = box->caret; }
            return true;
        }
        default:
            if (key < 32 || key >= 127 || n + 1 >= box->capacity) { return false; }
            for (size_t i = n + 1; i > box->caret; --i) { box->text[i] = box->text[i - 1]; }
            box->text[box->caret++] = (char)key;
            return true;
    }
}

static unsigned thumb(struct ui_rect r, unsigned total, unsigned visible)
{
    if (r.h <= 0 || total <= visible) { return r.h > 0 ? (unsigned)r.h : 0; }
    unsigned size = (unsigned)((uint64_t)(unsigned)r.h * visible / total);
    return size < 12 ? (unsigned)low(r.h, 12) : size;
}

void ui_scrollbar(const struct ui *ui, struct ui_rect r, unsigned position, unsigned total, unsigned visible)
{
    ui_box(ui, r, 0x121d2b, 255);
    if (r.h <= 0 || r.w <= 4 || total <= visible) { return; }
    unsigned size = thumb(r, total, visible);
    if (position > total - visible) { position = total - visible; }
    unsigned at = (unsigned)((uint64_t)((unsigned)r.h - size) * position / (total - visible));
    ui_box(ui, (struct ui_rect){r.x + 2, r.y + (int)at, r.w - 4, (int)size}, 0x779dca, 255);
}

unsigned ui_scroll_to(struct ui_rect r, int y, unsigned total, unsigned visible)
{
    if (r.h <= 0 || total <= visible) { return 0; }
    unsigned size = thumb(r, total, visible), travel = (unsigned)r.h - size;
    if (!travel) { return 0; }
    int64_t point = (int64_t)y - r.y - (int)size / 2;
    unsigned offset = point <= 0 ? 0 : point >= travel ? travel : (unsigned)point;
    return (unsigned)(((uint64_t)offset * (total - visible) + travel / 2) / travel);
}

void ui_scene_init(struct ui_scene *scene, struct ui_widget *widgets, unsigned count)
{ *scene = (struct ui_scene){.widgets = widgets, .count = count, .focus = count, .pressed = count}; }

bool ui_scene_layout(struct ui_scene *scene, struct ui_rect bounds, unsigned gap, bool vertical)
{
    if (!scene || !scene->count || !scene->widgets || bounds.w <= 0 || bounds.h <= 0 ||
        (int64_t)bounds.x + bounds.w > INT_MAX || (int64_t)bounds.y + bounds.h > INT_MAX) {
        return false;
    }
    unsigned length = (unsigned)(vertical ? bounds.h : bounds.w);
    uint64_t spacing = (uint64_t)gap * (scene->count - 1);
    if (spacing + scene->count > length) { return false; }
    unsigned available = length - (unsigned)spacing;
    unsigned step = available / scene->count, remainder = available % scene->count;
    uint64_t offset = 0;
    for (unsigned i = 0; i < scene->count; ++i) {
        int extent = (int)(step + (i < remainder));
        struct ui_rect row = bounds;
        if (vertical) {
            row.y += (int)offset;
            row.h = extent;
        } else {
            row.x += (int)offset;
            row.w = extent;
        }
        scene->widgets[i].bounds = row;
        offset += (unsigned)extent + (uint64_t)gap;
    }
    return true;
}

void ui_scene_draw(const struct ui_scene *scene, const struct ui *ui)
{
    for (unsigned i = 0; i < scene->count; ++i) {
        struct ui_widget *w = &scene->widgets[i];
        switch (w->kind) {
            case UI_WIDGET_BUTTON: (void)ui_button(ui, w->bounds, w->label, i == scene->focus, -1, -1); break;
            case UI_WIDGET_INPUT:
                if (w->input) { ui_textbox_draw(ui, w->bounds, w->input, i == scene->focus); }
                break;
            case UI_WIDGET_MENU:
            case UI_WIDGET_DOCK: (void)ui_menu(ui, w->bounds, w->items, w->count, w->selected, -1, -1); break;
            case UI_WIDGET_SCROLL: ui_scrollbar(ui, w->bounds, w->selected, w->total, w->visible); break;
        }
    }
}

unsigned ui_scene_pointer(struct ui_scene *scene, int x, int y, bool down)
{
    unsigned hit = scene->count;
    for (unsigned i = scene->count; i; i--) {
        if (ui_contains(scene->widgets[i - 1].bounds, x, y)) {
            hit = i - 1;
            break;
        }
    }
    bool was_down = scene->pointer_down;
    scene->pointer_down = down;
    if (down && !was_down) { scene->focus = scene->pressed = hit; }
    unsigned picked = scene->pressed;
    if (!down) { scene->pressed = scene->count; }
    if (picked == scene->count) { return scene->count; }
    struct ui_widget *w = &scene->widgets[picked];
    if (w->kind == UI_WIDGET_SCROLL && down) {
        w->selected = ui_scroll_to(w->bounds, y, w->total, w->visible);
        return picked;
    }
    if (down || !was_down || hit != picked) { return scene->count; }
    if (w->kind == UI_WIDGET_MENU || w->kind == UI_WIDGET_DOCK) {
        unsigned item = ui_menu(NULL, w->bounds, w->items, w->count, w->selected, x, y);
        if (item == w->count) { return scene->count; }
        w->selected = item;
    }
    return picked;
}

bool ui_scene_key(struct ui_scene *scene, int key)
{
    if ((key == '\t' || key == UI_BACKTAB) && scene->count) {
        unsigned focus = scene->focus;
        for (unsigned i = 0; i < scene->count; ++i) {
            if (key == UI_BACKTAB) {
                focus = !focus || focus >= scene->count ? scene->count - 1 : focus - 1;
            } else {
                focus = focus >= scene->count - 1 ? 0 : focus + 1;
            }
            const struct ui_widget *w = &scene->widgets[focus];
            if (w->bounds.w > 0 && w->bounds.h > 0) {
                scene->focus = focus;
                return true;
            }
        }
        return false;
    }
    if (scene->focus >= scene->count) { return false; }
    struct ui_widget *w = &scene->widgets[scene->focus];
    if ((w->kind == UI_WIDGET_MENU || w->kind == UI_WIDGET_DOCK) && w->count &&
        (key == UI_UP || key == UI_DOWN || key == UI_HOME || key == UI_END)) {
        unsigned at = w->selected < w->count ? w->selected : 0;
        if (key == UI_HOME) { at = 0; }
        if (key == UI_END) { at = w->count - 1; }
        if (key == UI_UP && at) { --at; }
        if (key == UI_DOWN && at < w->count - 1) { ++at; }
        w->selected = at;
        return true;
    }
    return w->kind == UI_WIDGET_INPUT && w->input && ui_textbox_key(w->input, key);
}

unsigned ui_scene_activate(const struct ui_scene *scene, int key)
{
    if (scene->focus >= scene->count || (key != '\r' && key != '\n' && key != ' ')) { return scene->count; }
    const struct ui_widget *w = &scene->widgets[scene->focus];
    if (w->bounds.w <= 0 || w->bounds.h <= 0) { return scene->count; }
    return w->kind == UI_WIDGET_BUTTON || ((w->kind == UI_WIDGET_MENU || w->kind == UI_WIDGET_DOCK) && w->count)
        ? scene->focus
        : scene->count;
}

static uint16_t blend565(uint16_t base, uint16_t ink, unsigned coverage)
{
    unsigned background = 4 - coverage;
    unsigned r = ((base >> 11) * background + (ink >> 11) * coverage + 2) / 4;
    unsigned g = (((base >> 5) & 63) * background + ((ink >> 5) & 63) * coverage + 2) / 4;
    unsigned b = ((base & 31) * background + (ink & 31) * coverage + 2) / 4;
    return (uint16_t)(r << 11 | g << 5 | b);
}

static unsigned terminal_width(uint32_t code)
{
    return (code >= 0x1100 && code <= 0x115f) || code == 0x2329 || code == 0x232a ||
            (code >= 0x2e80 && code <= 0xa4cf && code != 0x303f) || (code >= 0xac00 && code <= 0xd7a3) ||
            (code >= 0xf900 && code <= 0xfaff) || (code >= 0xfe10 && code <= 0xfe19) ||
            (code >= 0xfe30 && code <= 0xfe6f) || (code >= 0xff01 && code <= 0xff60) ||
            (code >= 0xffe0 && code <= 0xffe6) || (code >= 0x1f300 && code <= 0x1faff) ||
            (code >= 0x20000 && code <= 0x3fffd)
        ? 2
        : 1;
}

static void terminal_newline(struct ui_terminal *terminal)
{
    terminal->row = (terminal->row + 1) % UI_TERM_ROWS;
    terminal->column = 0;
    for (unsigned i = 0; i < UI_TERM_COLUMNS; ++i) { terminal->cells[terminal->row][i] = (struct ui_term_cell){0}; }
}

static unsigned terminal_start(const struct ui_term_cell *line, unsigned column)
{ return column && line[column - 1].width == 2 ? column - 1 : column; }

static void terminal_erase(struct ui_term_cell *line, unsigned column)
{
    unsigned i = terminal_start(line, column);
    if (line[i].width == 2) { line[i + 1] = (struct ui_term_cell){0}; }
    line[i] = (struct ui_term_cell){0};
}

static void terminal_scalar(struct ui_terminal *terminal, const unsigned char *bytes, unsigned n, uint32_t code)
{
    struct ui_term_cell *line = terminal->cells[terminal->row];
    if (utf8_mark(code) && terminal->column) {
        struct ui_term_cell *cell = &line[terminal_start(line, terminal->column - 1)];
        if (cell->bytes) {
            if (n <= sizeof(cell->text) - cell->bytes) {
                for (unsigned i = 0; i < n; ++i) { cell->text[cell->bytes++] = bytes[i]; }
            }
            return;
        }
    }
    unsigned width = terminal_width(code);
    if (terminal->column + width > UI_TERM_COLUMNS) {
        terminal_newline(terminal);
        line = terminal->cells[terminal->row];
    }
    for (unsigned i = 0; i < width; ++i) { terminal_erase(line, terminal->column + i); }
    struct ui_term_cell *cell = &line[terminal->column];
    cell->bytes = n;
    cell->width = width;
    for (unsigned i = 0; i < n; ++i) { cell->text[i] = bytes[i]; }
    terminal->column += width;
}

void ui_terminal_feed(struct ui_terminal *terminal, const unsigned char *bytes, size_t count)
{
    static const unsigned char replacement[] = {0xef, 0xbf, 0xbd};
    for (size_t i = 0; i < count; ++i) {
        unsigned char byte = bytes[i];
        if (terminal->pending) {
            bool continuation = (byte & 0xc0) == 0x80;
            if (continuation) {
                terminal->sequence[terminal->pending++] = byte;
                if (terminal->pending < terminal->expected) { continue; }
            }
            uint32_t code;
            if (continuation && utf8_decode(terminal->sequence, terminal->pending, &code)) {
                if (code >= 0xa0) { terminal_scalar(terminal, terminal->sequence, terminal->pending, code); }
            } else {
                terminal_scalar(terminal, replacement, sizeof(replacement), 0xfffd);
            }
            terminal->pending = 0;
            if (continuation) { continue; }
        }
        if (terminal->escape) {
            terminal->escape = (terminal->escape == 1 && byte == '[') || (terminal->escape == 2 && byte < 0x40) ? 2 : 0;
        } else if (byte == 27) {
            terminal->escape = 1;
        } else if (byte == '\r') {
            terminal->column = 0;
        } else if (byte == '\n') {
            terminal_newline(terminal);
        } else if (byte == '\b' || byte == 127) {
            if (!terminal->column) { continue; }
            struct ui_term_cell *line = terminal->cells[terminal->row];
            terminal->column = terminal_start(line, terminal->column - 1);
            terminal_erase(line, terminal->column);
        } else if (byte >= 32 && byte <= 126) {
            terminal_scalar(terminal, &byte, 1, byte);
        } else if (byte >= 0xc2 && byte <= 0xf4) {
            terminal->expected = byte < 0xe0 ? 2 : byte < 0xf0 ? 3 : 4;
            terminal->pending = 1;
            terminal->sequence[0] = byte;
        } else if (byte >= 128) {
            terminal_scalar(terminal, replacement, sizeof(replacement), 0xfffd);
        }
    }
}

size_t ui_terminal_line(const struct ui_terminal *terminal, unsigned row, char *buffer, size_t capacity)
{
    if (!capacity) { return 0; }
    const struct ui_term_cell *line = terminal->cells[row % UI_TERM_ROWS];
    unsigned end = UI_TERM_COLUMNS;
    while (end && !line[end - 1].bytes) { --end; }
    size_t written = 0;
    for (unsigned i = 0; i < end;) {
        const struct ui_term_cell *cell = &line[i];
        if (!cell->bytes) {
            if (written + 1 >= capacity) { break; }
            buffer[written++] = ' ';
            ++i;
            continue;
        }
        if (cell->bytes >= capacity - written) { break; }
        for (unsigned byte = 0; byte < cell->bytes; ++byte) { buffer[written++] = (char)cell->text[byte]; }
        i += cell->width;
    }
    buffer[written] = 0;
    return written;
}

static void accent(uint8_t glyph[8], uint32_t mark)
{
    if (mark == 0x0308) {
        glyph[0] |= 0x24;
    } else if (mark == 0x0301) {
        glyph[0] |= 0x10;
        glyph[1] |= 0x08;
    } else if (mark == 0x0300) {
        glyph[0] |= 0x08;
        glyph[1] |= 0x10;
    } else if (mark == 0x0303) {
        glyph[0] |= 0x34;
    } else {
        glyph[0] |= 0x18;
    }
}

void ui_utf8_glyph(const unsigned char *p, size_t bytes, uint8_t glyph[8])
{
    static const uint8_t missing[] = {0x7e, 0x42, 0x5a, 0x52, 0x4a, 0x5a, 0x42, 0x7e};
    static const char latin[] = "AAAAAA?CEEEEIIIIDNOOOOO?OUUUUY??aaaaaa?ceeeeiiiidnooooo?ouuuuy?y";
    uint32_t code, mark = 0;
    size_t n = utf8_decode(p, bytes, &code);
    if (!n) { code = 0xfffd; }
    if (code >= 0xc0 && code <= 0xff && latin[code - 0xc0] != '?') {
        unsigned accent_index = (code >= 0xe0 ? code - 0xe0 : code - 0xc0);
        static const uint16_t marks[] = {0x0300, 0x0301, 0x0302, 0x0303, 0x0308, 0x030a};
        mark = accent_index < 6                        ? marks[accent_index]
            : accent_index == 17                       ? 0x0303
            : accent_index >= 8 && accent_index <= 11  ? marks[accent_index == 11 ? 4 : accent_index - 8]
            : accent_index >= 12 && accent_index <= 15 ? marks[accent_index == 15 ? 4 : accent_index - 12]
            : accent_index >= 18 && accent_index <= 22 ? marks[accent_index == 22 ? 4 : accent_index - 18]
            : accent_index >= 25 && accent_index <= 28 ? marks[accent_index == 28 ? 4 : accent_index - 25]
                                                       : 0;
        code = (unsigned char)latin[code - 0xc0];
    }
    if (code == '\t') { code = ' '; }
    const uint8_t *base = code >= 32 && code <= 126 ? font[code - 32] : missing;
    for (unsigned row = 0; row < 8; ++row) { glyph[row] = base[row]; }
    if (mark) { accent(glyph, mark); }
    while (n && n < bytes) {
        size_t next = utf8_decode(p + n, bytes - n, &mark);
        if (!next || !utf8_mark(mark)) { break; }
        accent(glyph, mark);
        n += next;
    }
}

void ui_text565(
    uint16_t *pixels, unsigned width, unsigned height, unsigned stride, unsigned x, unsigned y, const char *text,
    uint16_t ink, unsigned size)
{
    if (!pixels || !text || (size != 8 && size != 16 && size != 32) || stride < width || x >= width || y >= height ||
        height > SIZE_MAX / stride) {
        return;
    }
    unsigned dx = size == 32 ? 2 : 1, dy = size / 8;
    const unsigned char *p = (const unsigned char *)text;
    size_t length = 0;
    while (p[length]) { ++length; }
    for (size_t at = 0; at < length && x < width;) {
        size_t next = utf8_next(p, length, at);
        uint8_t glyph[8];
        ui_utf8_glyph(p + at, next - at, glyph);
        at = next;
        unsigned mask = 0;
        for (unsigned row = 0; row < 8; ++row) { mask |= glyph[row]; }
        unsigned left = 0, right = 0;
        if (mask) {
            while (!(mask & (1u << left))) { ++left; }
            right = 7;
            while (!(mask & (1u << right))) { --right; }
        }
        unsigned advance = mask ? (right - left + 2) * dx : 4 * dx;
        for (unsigned row = 0; mask && row < size + 1 && row < height - y; ++row) {
            for (unsigned col = 0; col < advance && col < width - x; ++col) {
                unsigned coverage = 0;
                for (unsigned iy = 0; iy < 2; ++iy) {
                    unsigned sy = 2 * row + iy;
                    if (!sy) { continue; }
                    unsigned gy = (sy - 1) / (2 * dy);
                    for (unsigned ix = 0; ix < 2; ++ix) {
                        unsigned sx = 2 * col + ix;
                        if (!sx) { continue; }
                        unsigned gx = (sx - 1) / (2 * dx) + left;
                        if (gy < 8 && gx <= right) { coverage += (glyph[gy] >> gx) & 1u; }
                    }
                }
                if (coverage) {
                    uint16_t *pixel = pixels + (size_t)(y + row) * stride + x + col;
                    *pixel = blend565(*pixel, ink, coverage);
                }
            }
        }
        if (advance >= width - x) { break; }
        x += advance;
    }
}
