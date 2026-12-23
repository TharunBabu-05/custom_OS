#include "framebuffer.h"
#include "font8x8.h"
#include "box_glyphs.h"

enum { GLYPH_WIDTH = 8, GLYPH_HEIGHT = 16, DEFAULT_FG = 15, DEFAULT_BG = 0 };

static unsigned pixel_bytes(const struct fb_terminal *terminal) { return terminal->mode.format == FB_RGB565 ? 2 : 4; }

static void
fill(struct fb_terminal *terminal, unsigned first_x, unsigned first_y, unsigned width, unsigned height, uint32_t rgb)
{
    if (!terminal->pixels) { return; }
    unsigned bytes = pixel_bytes(terminal);
    uint32_t color = fb_pixel_color(terminal->mode.format, rgb);
    for (unsigned y = 0; y < height; ++y) {
        volatile unsigned char *row =
            terminal->pixels + (size_t)(first_y + y) * terminal->mode.stride + first_x * bytes;
        if (bytes == 2) {
            volatile uint16_t *p = (volatile uint16_t *)row;
            for (unsigned x = 0; x < width; ++x) { p[x] = (uint16_t)color; }
        } else {
            volatile uint32_t *p = (volatile uint32_t *)row;
            for (unsigned x = 0; x < width; ++x) { p[x] = color; }
        }
    }
    if (terminal->damage) { terminal->damage(terminal->damage_context, first_x, first_y, width, height); }
}

static unsigned glyph_height(const struct fb_mode *mode)
{ return mode->height >= GLYPH_HEIGHT ? GLYPH_HEIGHT : GLYPH_WIDTH; }

size_t fb_terminal_cells(const struct fb_mode *mode)
{ return fb_mode_valid(mode) ? (mode->width / GLYPH_WIDTH) * (mode->height / glyph_height(mode)) : 0; }

bool fb_terminal_attach(
    struct fb_terminal *terminal, const struct fb_mode *mode, volatile void *pixels, fb_cell *cells, size_t capacity)
{
    size_t count = fb_terminal_cells(mode);
    if (!terminal || !count || !pixels || ((uintptr_t)pixels & 3) || !cells || capacity < count ||
        mode->size - 1 > UINTPTR_MAX - (uintptr_t)pixels) {
        return false;
    }
    struct fb_mode geometry = *mode;
    *terminal = (struct fb_terminal){
        .mode = geometry,
        .pixels = pixels,
        .cells = cells,
        .glyph_width = GLYPH_WIDTH,
        .glyph_height = glyph_height(&geometry),
        .columns = geometry.width / GLYPH_WIDTH,
        .rows = geometry.height / glyph_height(&geometry),
        .foreground = DEFAULT_FG};
    return true;
}
bool fb_terminal_font(struct fb_terminal *terminal, unsigned scale, size_t capacity)
{
    if (scale != 1 && scale != 2) { return false; }
    unsigned width = GLYPH_WIDTH * scale, height = glyph_height(&terminal->mode) * scale;
    unsigned columns = terminal->mode.width / width, rows = terminal->mode.height / height;
    if (!columns || !rows || (size_t)columns * rows > capacity) { return false; }
    terminal->glyph_width = width;
    terminal->glyph_height = height;
    terminal->columns = columns;
    terminal->rows = rows;
    fb_terminal_clear(terminal);
    return true;
}

void fb_terminal_pattern(struct fb_terminal *terminal)
{
    static const uint32_t bars[] = {0xff0000, 0x00ff00, 0x0000ff, 0xffffff};
    for (unsigned i = 0; i < sizeof(bars) / sizeof(bars[0]); ++i) {
        unsigned left = i * terminal->mode.width / 4, right = (i + 1) * terminal->mode.width / 4;
        fill(terminal, left, 0, right - left, terminal->mode.height, bars[i]);
    }
}

static fb_cell cell(const struct fb_terminal *terminal, uint32_t ch)
{
    unsigned fg = terminal->foreground, bg = terminal->background;
    if (terminal->bright && fg < 8) { fg += 8; }
    if (terminal->reverse) {
        unsigned temp = fg;
        fg = bg;
        bg = temp;
    }
    return (fb_cell)(ch | (fg << 21) | (bg << 25));
}

static fb_cell *line_at(const struct fb_terminal *terminal, unsigned row)
{ return terminal->cells + ((terminal->top + row) % terminal->rows) * terminal->columns; }

uint32_t fb_terminal_codepoint(const struct fb_terminal *terminal, unsigned x, unsigned y)
{ return x < terminal->columns && y < terminal->rows ? line_at(terminal, y)[x] & FB_CELL_CODEPOINT : 0; }

static bool stroke(unsigned at, unsigned center, unsigned scale, unsigned weight)
{
    unsigned distance = at > center ? at - center : center - at;
    if (weight == 3) { return distance >= scale && distance < 3 * scale; }
    return weight != 0 && distance < weight * scale;
}
static unsigned box_coverage(uint32_t cp, unsigned x, unsigned y, unsigned w, unsigned h)
{
    unsigned value = box_glyphs[cp - 0x2500], coverage = 0;
    for (unsigned dy = 0; dy < 4; ++dy) {
        for (unsigned dx = 0; dx < 4; ++dx) {
            unsigned px = 4 * x + dx, py = 4 * y + dy;
            unsigned horizontal = px < 2 * w ? value & 3 : value >> 2 & 3;
            unsigned vertical = py < 2 * h ? value >> 4 & 3 : value >> 6;
            if (cp >= 0x2571 && cp <= 0x2573) {
                unsigned lhs = px * h, rhs = py * w, anti = (4 * h - 1 - py) * w;
                if ((cp != 0x2571 && (lhs > rhs ? lhs - rhs : rhs - lhs) < 2 * h) ||
                    (cp != 0x2572 && (lhs > anti ? lhs - anti : anti - lhs) < 2 * h)) {
                    ++coverage;
                }
            } else if (stroke(py, 2 * h, h / 8, horizontal) || stroke(px, 2 * w, w / 4, vertical)) {
                ++coverage;
            }
        }
    }
    return coverage;
}
static unsigned glyph_coverage(uint32_t cp, unsigned x, unsigned y, unsigned w, unsigned h)
{
    if (cp >= 0x2500 && cp <= 0x257f) { return box_coverage(cp, x, y, w, h); }
    if (cp == 0x2588) { return 16; }
    if (cp >= 0x2591 && cp <= 0x2593) { return 4 * (cp - 0x2590); }
    if (cp == 0xa0) { cp = ' '; }
    if (cp == 0x2212) { cp = '-'; }
    unsigned gx = x * 8 / w, gy = y * 8 / h;
    if (cp < 32 || cp > 126) {
        return gx == 1 || gx == 6 || gy == 0 || gy == 7 ? 16 : gx == gy && gx > 1 && gx < 6 ? 8 : 0;
    }
    const unsigned char *glyph = font[cp - 32];
    unsigned bit = 1u << gx, line = glyph[gy];
    if (line & bit) { return 16; }
    /* Soften diagonal corners between neighboring strokes. */
    unsigned neighbors = bit >> 1 | bit << 1;
    if (!(line & neighbors)) { return 0; }
    if ((gy && (glyph[gy - 1] & bit)) || (gy < 7 && (glyph[gy + 1] & bit))) { return 4; }
    return 0;
}
static uint32_t blend(uint32_t fg, uint32_t bg, unsigned coverage)
{
    unsigned rest = 16 - coverage;
    unsigned rb = (((fg & 0xff00ff) * coverage + (bg & 0xff00ff) * rest) >> 4) & 0xff00ff;
    unsigned g = (((fg & 0xff00) * coverage + (bg & 0xff00) * rest) >> 4) & 0xff00;
    return rb | g;
}
static void draw_cell(struct fb_terminal *terminal, unsigned x, unsigned y, fb_cell value)
{
    if (!terminal->pixels) { return; }
    static const uint32_t palette[] = {0x000000, 0xaa0000, 0x00aa00, 0xaa5500, 0x0000aa, 0xaa00aa, 0x00aaaa, 0xaaaaaa,
                                       0x555555, 0xff5555, 0x55ff55, 0xffff55, 0x5555ff, 0xff55ff, 0x55ffff, 0xffffff};
    uint32_t cp = value & FB_CELL_CODEPOINT, fg = palette[(value >> 21) & 15], bg = palette[(value >> 25) & 15];
    unsigned bytes = pixel_bytes(terminal), height = terminal->glyph_height, width = terminal->glyph_width;
    for (unsigned py = 0; py < height; ++py) {
        volatile unsigned char *row =
            terminal->pixels + ((size_t)y * height + py) * terminal->mode.stride + x * width * bytes;
        for (unsigned px = 0; px < width; ++px) {
            unsigned cover = glyph_coverage(cp, px, py, width, height);
            uint32_t color = fb_pixel_color(terminal->mode.format, blend(fg, bg, cover));
            if (bytes == 2) {
                ((volatile uint16_t *)row)[px] = (uint16_t)color;
            } else {
                ((volatile uint32_t *)row)[px] = color;
            }
        }
    }
    if (terminal->damage) { terminal->damage(terminal->damage_context, x * width, y * height, width, height); }
}

void fb_terminal_repaint(struct fb_terminal *terminal)
{
    fill(terminal, 0, 0, terminal->mode.width, terminal->mode.height, 0);
    for (unsigned y = 0; y < terminal->rows; ++y) {
        const fb_cell *line = line_at(terminal, y);
        for (unsigned x = 0; x < terminal->columns; ++x) { draw_cell(terminal, x, y, line[x]); }
    }
}

static void write_cell(struct fb_terminal *terminal, fb_cell *line, unsigned x, unsigned y, fb_cell value)
{
    if (line[x] == value) { return; }
    line[x] = value;
    draw_cell(terminal, x, y, value);
}

static void reset_style(struct fb_terminal *terminal)
{
    terminal->foreground = DEFAULT_FG;
    terminal->background = DEFAULT_BG;
    terminal->bright = false;
    terminal->reverse = false;
}

void fb_terminal_clear(struct fb_terminal *terminal)
{
    fill(terminal, 0, 0, terminal->mode.width, terminal->mode.height, 0);
    terminal->x = terminal->y = terminal->top = terminal->saved_x = terminal->saved_y = 0;
    terminal->wrap = false;
    terminal->escape = FB_TEXT;
    terminal->utf8_left = 0;
    reset_style(terminal);
    fb_cell blank = cell(terminal, ' ');
    for (size_t i = 0; i < (size_t)terminal->rows * terminal->columns; ++i) { terminal->cells[i] = blank; }
}

static void newline(struct fb_terminal *terminal)
{
    terminal->x = 0;
    terminal->wrap = false;
    if (terminal->y + 1 < terminal->rows) {
        ++terminal->y;
        return;
    }
    /* The text rows rotate in RAM. Compare the tiles before rotation and
     * update only places where the glyph or style changes. */
    for (unsigned y = 0; y + 1 < terminal->rows; ++y) {
        const fb_cell *old = line_at(terminal, y), *next = line_at(terminal, y + 1);
        for (unsigned x = 0; x < terminal->columns; ++x) {
            if (old[x] != next[x]) { draw_cell(terminal, x, y, next[x]); }
        }
    }
    fb_cell *old_bottom = line_at(terminal, terminal->rows - 1), *new_bottom = line_at(terminal, 0);
    fb_cell blank = cell(terminal, ' ');
    for (unsigned x = 0; x < terminal->columns; ++x) {
        if (old_bottom[x] != blank) { draw_cell(terminal, x, terminal->rows - 1, blank); }
        new_bottom[x] = blank;
    }
    terminal->top = (terminal->top + 1) % terminal->rows;
}

static void print(struct fb_terminal *terminal, uint32_t ch)
{
    if (terminal->wrap) { newline(terminal); }
    write_cell(terminal, line_at(terminal, terminal->y), terminal->x, terminal->y, cell(terminal, ch));
    terminal->wrap = terminal->x + 1 == terminal->columns;
    if (!terminal->wrap) { ++terminal->x; }
}

static void erase_line(struct fb_terminal *terminal, unsigned y, unsigned first, unsigned end)
{
    fb_cell *line = line_at(terminal, y), blank = cell(terminal, ' ');
    for (unsigned x = first; x < end; ++x) { write_cell(terminal, line, x, y, blank); }
}

static unsigned min(unsigned a, unsigned b) { return a < b ? a : b; }

static void style(struct fb_terminal *terminal, unsigned code)
{
    if (!code) {
        reset_style(terminal);
    } else if (code == 1 || code == 22) {
        terminal->bright = code == 1;
    } else if (code == 7 || code == 27) {
        terminal->reverse = code == 7;
    } else if (code == 39) {
        terminal->foreground = DEFAULT_FG;
    } else if (code == 49) {
        terminal->background = DEFAULT_BG;
    } else if (code >= 30 && code <= 37) {
        terminal->foreground = code - 30;
    } else if (code >= 40 && code <= 47) {
        terminal->background = code - 40;
    } else if (code >= 90 && code <= 97) {
        terminal->foreground = code - 90 + 8;
    } else if (code >= 100 && code <= 107) {
        terminal->background = code - 100 + 8;
    }
}

static void csi(struct fb_terminal *terminal, char final)
{
    unsigned a = terminal->arguments[0], step = a ? a : 1;
    if (terminal->private_csi) {
        if (final == 'h' || final == 'l') {
            for (unsigned i = 0; i <= terminal->argument; ++i) {
                if (terminal->arguments[i] == 1000) { terminal->mouse_click = final == 'h'; }
                if (terminal->arguments[i] == 1006) { terminal->mouse_sgr = final == 'h'; }
            }
        }
        return;
    }
    if (final == 'm') {
        for (unsigned i = 0; i <= terminal->argument; ++i) {
            unsigned code = terminal->arguments[i];
            /* Ignore an extended-color parameter as a unit. */
            if (code == 38 || code == 48) {
                if (i == terminal->argument) { break; }
                unsigned mode = terminal->arguments[++i];
                if (mode == 5) {
                    ++i;
                } else if (mode == 2) {
                    i += 3;
                } else {
                    break;
                }
            } else {
                style(terminal, code);
            }
        }
        return;
    }
    switch (final) {
        case 'A': terminal->y -= min(terminal->y, step); break;
        case 'B': terminal->y = min(terminal->y + step, terminal->rows - 1); break;
        case 'C': terminal->x = min(terminal->x + step, terminal->columns - 1); break;
        case 'D': terminal->x -= min(terminal->x, step); break;
        case 'H':
        case 'f':
            terminal->y = min(step - 1, terminal->rows - 1);
            terminal->x = min(terminal->arguments[1] ? terminal->arguments[1] - 1 : 0, terminal->columns - 1);
            break;
        case 'G': terminal->x = min(step - 1, terminal->columns - 1); break;
        case 'K':
            if (a <= 2) {
                erase_line(
                    terminal, terminal->y, a == 0 ? terminal->x : 0, a == 1 ? terminal->x + 1 : terminal->columns);
            }
            break;
        case 'J':
            if (a > 2) { return; }
            for (unsigned y = 0; y < terminal->rows; ++y) {
                if ((a == 0 && y < terminal->y) || (a == 1 && y > terminal->y)) { continue; }
                erase_line(
                    terminal, y, a == 0 && y == terminal->y ? terminal->x : 0,
                    a == 1 && y == terminal->y ? terminal->x + 1 : terminal->columns);
            }
            break;
        case 's':
            terminal->saved_x = terminal->x;
            terminal->saved_y = terminal->y;
            return;
        case 'u':
            terminal->x = terminal->saved_x;
            terminal->y = terminal->saved_y;
            break;
        default: return;
    }
    terminal->wrap = false;
}

static void ascii(struct fb_terminal *terminal, unsigned char ch)
{
    if (ch == '\033') {
        terminal->escape = FB_ESC;
        return;
    }
    if (terminal->escape == FB_ESC) {
        terminal->escape = ch == '[' ? FB_CSI : FB_TEXT;
        terminal->argument = 0;
        terminal->ignore_csi = terminal->private_csi = false;
        for (unsigned i = 0; i < sizeof(terminal->arguments) / sizeof(terminal->arguments[0]); ++i) {
            terminal->arguments[i] = 0;
        }
        return;
    }
    if (terminal->escape == FB_CSI) {
        if (ch >= '@' && ch <= '~') {
            terminal->escape = FB_TEXT;
            if (!terminal->ignore_csi) { csi(terminal, ch); }
        } else if (ch >= '0' && ch <= '9') {
            unsigned *arg = &terminal->arguments[terminal->argument];
            *arg = min(*arg * 10 + (unsigned)(ch - '0'), 9999);
        } else if (ch == ';') {
            if (terminal->argument + 1 < sizeof(terminal->arguments) / sizeof(terminal->arguments[0])) {
                ++terminal->argument;
            } else {
                terminal->ignore_csi = true;
            }
        } else if (ch == '?' && !terminal->argument && !terminal->arguments[0] && !terminal->private_csi) {
            terminal->private_csi = true;
        } else if (ch < 32) {
            terminal->escape = FB_TEXT;
        } else {
            terminal->ignore_csi = true;
        }
        if (ch >= 32) { return; }
    }
    if (ch == '\n') {
        newline(terminal);
    } else if (ch == '\r') {
        terminal->x = 0;
        terminal->wrap = false;
    } else if (ch == '\b') {
        if (terminal->wrap) {
            terminal->wrap = false;
        } else if (terminal->x) {
            --terminal->x;
        }
    } else if (ch == '\t') {
        if (terminal->wrap) { newline(terminal); }
        unsigned spaces = 4 - (terminal->x & 3);
        while (spaces--) { print(terminal, ' '); }
    } else if (ch >= 32 && ch <= 126) {
        print(terminal, (unsigned char)ch);
    }
}

void fb_terminal_putc(struct fb_terminal *terminal, char byte)
{
    unsigned ch = (unsigned char)byte;
    if (terminal->utf8_left) {
        unsigned low = 0x80, high = 0xbf, lead = terminal->codepoint;
        if (terminal->utf8_left == 3 && lead == 0) { low = 0x90; }
        if (terminal->utf8_left == 3 && lead == 4) { high = 0x8f; }
        if (terminal->utf8_left == 2 && lead == 0) { low = 0xa0; }
        if (terminal->utf8_left == 2 && lead == 13) { high = 0x9f; }
        if (ch >= low && ch <= high) {
            terminal->codepoint = (lead << 6) | (ch & 63);
            if (!--terminal->utf8_left) { print(terminal, terminal->codepoint); }
            return;
        }
        terminal->utf8_left = 0;
        print(terminal, 0xfffd);
    }
    if (ch < 128) {
        ascii(terminal, (unsigned char)ch);
        return;
    }
    terminal->escape = FB_TEXT;
    if (ch >= 0xc2 && ch <= 0xdf) {
        terminal->codepoint = ch & 31;
        terminal->utf8_left = 1;
    } else if (ch >= 0xe0 && ch <= 0xef) {
        terminal->codepoint = ch & 15;
        terminal->utf8_left = 2;
    } else if (ch >= 0xf0 && ch <= 0xf4) {
        terminal->codepoint = ch & 7;
        terminal->utf8_left = 3;
    } else {
        print(terminal, 0xfffd);
    }
}
