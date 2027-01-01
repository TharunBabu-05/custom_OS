#include "fb_desktop.h"
#include "console.h"
#include "cpu.h"
#include "font8x8.h"
#include "framebuffer.h"
#include "process.h"
#include "vfs.h"
#include "heap.h"
#include "image_raw.h"
#include "xhci_test.h"
#include "desktop_canvas.h"
#include "desktop_clipboard.h"
#include "desktop_control.h"
#include "ui.h"
#include "vector_path.h"
#include "accounts.h"
#include "crypto.h"
#include "virtio_gpu.h"
#include "input_axis.h"
#include <string.h>

enum {
    WINDOWS = 4,
    WIDTH = 672,
    HEIGHT = 384,
    TITLE = 26,
    BAR = 36,
    COLS = WIDTH / 8,
    ROWS = HEIGHT / 16,
    SURFACE_BYTES = WIDTH * HEIGHT * 4,
    PAGES = SURFACE_BYTES / PAGE_SIZE
};
struct window {
    int x, y, width, height;
    uint64_t physical;
    struct fb_terminal terminal;
    fb_cell cells[COLS * ROWS];
};
static struct {
    struct fb_mode mode;
    uint64_t composition;
    unsigned composition_pages;
    struct window windows[WINDOWS];
    unsigned order[WINDOWS], focus, buttons;
    int x, y, drag_x, drag_y, pending;
    uint64_t redraw_at, refresh_at, painted_pixels, frames;
    uint64_t touch_taps, touch_scrolls, touch_pinches;
    uint64_t canvas_frame_at;
    unsigned canvas_latency[64], canvas_sample_count, canvas_sample_next;
    struct ui_tiles damage;
    bool dirty, gpu_cursor;
    struct ui_rect clip;
    struct desktop_settings settings;
    unsigned uid, gid;
    bool active, pressed, dragging, resizing, control, selecting, large_text;
    unsigned selection_vt, selection_first, selection_last;
    bool selection;
    unsigned paste_vt, paste_at, paste_size;
    unsigned char paste[CLIP_CAPACITY];
} desktop;

static struct {
    uint32_t *front, *back;
    uint64_t owner;
    size_t staged;
    bool open, valid, input, focus;
    unsigned head, count;
    struct canvas_input events[32];
    uint64_t queued_at[32], input_at;
} canvas;
static uint64_t last_canvas_frames, last_desktop_pixels;
static struct ui_rect screen(void);
static void damage(struct ui_rect);
static const char display_path[] = "/data/display-profile";
static unsigned display_previous;
static uint64_t display_deadline;

struct desktop_identity {
    unsigned uid, gid;
};

static struct desktop_identity desktop_fs_enter(void)
{
    struct desktop_identity previous;
    fs_get_identity(&previous.uid, &previous.gid);
    vfs_identity(desktop.uid, desktop.gid);
    return previous;
}

static unsigned display_saved(void)
{
    unsigned char value[2] = {0};
    size_t bytes = 0;
    if (vfs_read(display_path, 0, value, sizeof(value), &bytes) == FS_OK && bytes == 1 &&
        (value[0] == 15 || value[0] == 30 || value[0] == 60)) {
        return value[0];
    }
    return 30;
}

static void display_preview(unsigned previous)
{
    if (!display_deadline) { display_previous = previous; }
    display_deadline = timer_ticks() + timer_frequency() * 15;
    console_write("Display preview: press Enter to keep, Escape to revert (15 seconds).\n");
}

static bool display_confirm(bool keep)
{
    unsigned char value = (unsigned char)desktop.settings.refresh_hz;
    bool saved = keep && vfs_write(display_path, &value, 1) == FS_OK && vfs_data_sync() == FS_OK;
    if (!saved) { desktop.settings.refresh_hz = display_previous; }
    display_deadline = 0;
    damage(screen());
    console_write(saved ? "Display refresh limit saved.\n" : "Display preview reverted.\n");
    return saved;
}
static unsigned last_canvas_p95, last_canvas_samples, last_refresh_hz;
static struct {
    char account[UOS_ACCOUNT_NAME];
    unsigned char secret[UOS_PASSWORD_MAX];
    unsigned used;
    bool active, denied, overflow;
} lock;
bool fb_desktop_locked(void) { return lock.active; }

static void desktop_lock(void)
{
    if (!lock.account[0]) {
        console_write("Enroll a lock account with desktop lock-account NAME.\n");
        return;
    }
    if (lock.active) { return; }
    desktop.pending = CONSOLE_NO_INPUT;
    desktop.paste_at = desktop.paste_size = 0;
    desktop.dragging = desktop.resizing = desktop.selecting = desktop.selection = false;
    desktop.pressed = false;
    desktop.buttons = 0;
    canvas.head = canvas.count = 0;
    desktop_clip_clear();
    lock.active = true;
    lock.denied = lock.overflow = false;
    damage(screen());
}

static void lock_key(int key)
{
    if (key == 13 || key == 10) {
        struct uos_credentials credentials;
        if (!lock.overflow && lock.used && accounts_authenticate(lock.account, lock.secret, lock.used, &credentials)) {
            lock.active = false;
            lock.denied = false;
        } else {
            lock.denied = true;
        }
        crypto_wipe(lock.secret, sizeof(lock.secret));
        lock.used = 0;
        lock.overflow = false;
    } else if (key == 27 || key == CONSOLE_RX_ERROR) {
        crypto_wipe(lock.secret, sizeof(lock.secret));
        lock.used = 0;
        lock.overflow = false;
    } else if ((key == 8 || key == 127) && lock.used) {
        lock.secret[--lock.used] = 0;
    } else if (key >= 32 && key < 127) {
        if (lock.used < sizeof(lock.secret)) {
            lock.secret[lock.used++] = (unsigned char)key;
        } else {
            lock.overflow = true;
        }
    }
    damage(screen());
}

static unsigned canvas_p95(void)
{
    unsigned samples = desktop.canvas_sample_count, sorted[64];
    for (unsigned i = 0; i < samples; ++i) {
        unsigned value = desktop.canvas_latency[i], j = i;
        for (; j && sorted[j - 1] > value; --j) { sorted[j] = sorted[j - 1]; }
        sorted[j] = value;
    }
    return samples ? sorted[(samples * 95 + 99) / 100 - 1] : 0;
}
static fb_cell resize_cells[COLS * ROWS];
struct preview {
    uint32_t *pixels;
    struct {
        uint32_t width, height;
    } info;
};
static struct preview wallpaper;
static struct {
    bool open, listing, more, bad_path, searching, query_focus, search_error;
    unsigned page, skip, count, cursor, highlight;
    uint64_t revision;
    char query[48];
    char cwd[RAMFS_PATH_MAX], name[14][RAMFS_PATH_MAX], text[768], selected[RAMFS_PATH_MAX];
    char previous_selection[RAMFS_PATH_MAX];
    bool directory[14];
    struct preview image;
} browser;

static int clamp(int n, int low, int high) { return n < low ? low : n > high ? high : n; }
static size_t text_length(const char *s)
{
    size_t n = 0;
    while (s[n]) { ++n; }
    return n;
}
static bool starts(const char *text, const char *prefix)
{
    while (*prefix) {
        if (*text++ != *prefix++) { return false; }
    }
    return true;
}
static bool equal(const char *text, const char *value) { return starts(text, value) && !text[text_length(value)]; }

static volatile uint32_t *row(int y)
{ return (volatile uint32_t *)(uintptr_t)desktop.composition + (size_t)y * desktop.mode.width; }

static struct ui_rect screen(void) { return (struct ui_rect){0, 0, (int)desktop.mode.width, (int)desktop.mode.height}; }

static struct ui_rect window_rect(const struct window *window)
{ return (struct ui_rect){window->x - 1, window->y - 1, window->width + 17, window->height + TITLE + 17}; }

static void damage(struct ui_rect r) { desktop.dirty |= ui_tiles_mark(&desktop.damage, screen(), r); }

static struct ui_rect padded(struct ui_rect r)
{
    r.w += 12;
    r.h += 12;
    return r;
}
static bool visible(struct ui_rect rect)
{
    struct ui_rect clip = ui_intersect(desktop.clip, rect);
    return clip.w && clip.h;
}

static void terminal_damage(void *context, unsigned x, unsigned y, unsigned width, unsigned height)
{
    const struct window *w = context;
    damage((struct ui_rect){w->x + (int)x, w->y + TITLE + (int)y, (int)width, (int)height});
}

static void rectangle(int x, int y, int w, int h, uint32_t rgb, unsigned alpha)
{
    struct ui_rect r = ui_intersect((struct ui_rect){x, y, w, h}, desktop.clip);
    if (!r.w) { return; }
    for (int j = r.y; j < r.y + r.h; ++j) {
        volatile uint32_t *p = row(j);
        for (int i = r.x; i < r.x + r.w; ++i) { p[i] = alpha == 255 ? 0xff000000 | rgb : ui_over(p[i], rgb, alpha); }
    }
}

static void ui_rectangle(struct ui_rect r, uint32_t rgb, unsigned alpha) { rectangle(r.x, r.y, r.w, r.h, rgb, alpha); }

static void title(int x, int y, const char *text)
{
    int scale = desktop.large_text ? 3 : 2;
    for (; *text; ++text, x += 4 * scale) {
        if (x + 4 * scale <= desktop.clip.x) { continue; }
        if (x >= desktop.clip.x + desktop.clip.w) { break; }
        unsigned char ch = (unsigned char)*text;
        if (ch < 32 || ch > 126) { ch = '?'; }
        for (int j = 0; j < 8; ++j) {
            unsigned bits = font[ch - 32][j];
            for (int i = 0; i < 8; ++i) {
                if ((bits >> i) & 1) {
                    rectangle(
                        x + i * scale / 2, y + j * scale / 2, (i + 1) * scale / 2 - i * scale / 2,
                        (j + 1) * scale / 2 - j * scale / 2, 0xf1f5ff, 255);
                }
            }
        }
    }
}
static void label(int x, int y, const char *text, unsigned columns)
{
    char name[80];
    if (desktop.large_text) { columns = columns * 2 / 3; }
    unsigned i = 0;
    for (; text[i] && i < columns && i + 1 < sizeof(name); ++i) { name[i] = text[i]; }
    name[i] = 0;
    title(x, y, name);
}

static int control_shift(void)
{
    struct ui_rect panel = desktop_control_bounds();
    int room = (int)desktop.mode.width - panel.x - panel.w - 12;
    return clamp(room, -panel.x, 0);
}

static struct ui_rect control_bounds(void)
{
    struct ui_rect panel = desktop_control_bounds();
    panel.x += control_shift();
    return panel;
}

static void control_rectangle(struct ui_rect r, uint32_t rgb, unsigned alpha)
{
    r.x += control_shift();
    ui_rectangle(r, rgb, alpha);
}

static void control_title(int x, int y, const char *text) { title(x + control_shift(), y, text); }

/* The kernel reads only the fixed raw format (image_raw.h). PNG and BMP are
 * decoded in user space by "imgview -raw OUT FILE". */
static bool read_image(const char *path, struct preview *view)
{
    uint32_t bytes, width, height;
    unsigned char header[IMAGE_RAW_HEADER];
    size_t count = 0;
    if (vfs_file_size(path, &bytes) != FS_OK || bytes < IMAGE_RAW_HEADER ||
        vfs_read(path, 0, header, sizeof(header), &count) != FS_OK || count != sizeof(header) ||
        !image_raw_header(header, bytes, &width, &height)) {
        return false;
    }
    size_t n = (size_t)width * height;
    uint32_t *pixels = kmalloc(n * sizeof(*pixels));
    bool ok = pixels && vfs_read(path, IMAGE_RAW_HEADER, pixels, n * sizeof(*pixels), &count) == FS_OK &&
        count == n * sizeof(*pixels);
    if (!ok) {
        (void)kfree(pixels);
        return false;
    }
    (void)kfree(view->pixels);
    *view = (struct preview){pixels, {width, height}};
    return true;
}

static bool encoded_image(const char *path)
{
    unsigned char magic[8];
    size_t count = 0;
    if (vfs_read(path, 0, magic, sizeof(magic), &count) != FS_OK || count < 2) { return false; }
    return (magic[0] == 'B' && magic[1] == 'M') ||
        (count == 8 && magic[0] == 0x89 && magic[1] == 'P' && magic[2] == 'N' && magic[3] == 'G');
}

static void picture(const struct preview *view, int x, int y, unsigned w, unsigned h)
{
    if (!view->pixels) { return; }
    struct ui_rect clip = ui_intersect(desktop.clip, (struct ui_rect){x, y, (int)w, (int)h});
    if (!clip.w) { return; }
    for (int j = clip.y; j < clip.y + clip.h; ++j) {
        unsigned yy = (unsigned)(j - y) * view->info.height / h;
        const uint32_t *source = view->pixels + (size_t)yy * view->info.width;
        volatile uint32_t *dest = row(j);
        for (int i = clip.x; i < clip.x + clip.w; ++i) {
            uint32_t p = source[(unsigned)(i - x) * view->info.width / w];
            dest[i] = (p >> 24) == 255 ? p : ui_over(dest[i], p, p >> 24);
        }
    }
}

enum { FILE_W = 620, FILE_H = 454 };
static struct ui_rect files_rect, files_dialog, canvas_rect;
static int tab_pitch;
#define FILE_X (files_rect.x)
#define FILE_Y (files_rect.y)
#define FILES_BUTTON (12 + tab_pitch * WINDOWS)
#define CUBE_BUTTON (FILES_BUTTON + 110)
#define CONTROL_BUTTON (CUBE_BUTTON + 110)
static struct canvas_region canvas_region;
static struct ui_rect bar(void)
{ return (struct ui_rect){0, (int)desktop.mode.height - BAR, (int)desktop.mode.width, BAR}; }

static void draw_browser(const struct ui *ui)
{
    int x = FILE_X, y = FILE_Y;
    if (desktop.settings.shadows) { rectangle(x + 5, y + 5, FILE_W, FILE_H, 0x03050c, 170); }
    rectangle(x, y, FILE_W, FILE_H, 0x18273a, 255);
    rectangle(x, y, FILE_W, TITLE, 0x26548a, 255);
    title(x + 12, y + 9, "Files");
    title(x + FILE_W - 20, y + 9, "X");
    title(x + 12, y + 35, "Up");
    const char *path = browser.listing ? browser.cwd : browser.selected;
    label(x + 64, y + 35, path, 60);
    if (browser.query_focus) {
        rectangle(x + 4, y + 29, FILE_W - 8, 25, 0x28569a, 255);
        title(x + 12, y + 36, "Find");
        label(x + 76, y + 36, browser.query, 44);
    }
    if (browser.listing) {
        for (unsigned i = 0; i < browser.count; ++i) {
            int at = y + 57 + (int)i * 23;
            if (!(i & 1)) { rectangle(x + 8, at, FILE_W - 16, 22, 0x20354b, 255); }
            if (i == browser.highlight) { rectangle(x + 8, at, FILE_W - 16, 22, 0x3266a2, 255); }
            vector_icon(
                ui, (struct ui_rect){x + 16, at + 2, 18, 18}, browser.directory[i] ? DESKTOP_FOLDER : DESKTOP_FILE,
                browser.directory[i] ? 0xf0c47a : 0x96bdf1);
            label(x + 50, at + 7, browser.name[i], 65);
        }
        if (browser.page) { title(x + 12, y + FILE_H - 24, "Previous"); }
        if (browser.more) { title(x + FILE_W - 54, y + FILE_H - 24, "Next"); }
        if (browser.searching || browser.search_error) {
            title(
                x + 114, y + FILE_H - 24,
                browser.searching ? "Searching - Esc cancels" : "Search changed - press / to retry");
        }
    } else if (browser.image.pixels) {
        unsigned w = FILE_W - 32, h = FILE_H - 88;
        if ((uint64_t)w * browser.image.info.height > (uint64_t)h * browser.image.info.width) {
            w = h * browser.image.info.width / browser.image.info.height;
        } else {
            h = w * browser.image.info.height / browser.image.info.width;
        }
        if (w && h) { picture(&browser.image, x + 16, y + 59, w, h); }
    } else {
        char line[73];
        unsigned n = 0, rows = 0;
        for (const char *p = browser.text; rows < 22; ++p) {
            if (!*p || *p == '\n' || n == sizeof(line) - 1) {
                line[n] = 0;
                title(x + 12, y + 62 + (int)rows++ * 16, line);
                n = 0;
                if (!*p) { break; }
                if (*p == '\n') { continue; }
            }
            if (*p != '\r') { line[n++] = *p; }
        }
    }
}

static void directory_entry(const char *name, bool folder, size_t bytes, void *context)
{
    (void)bytes;
    (void)context;
    if (browser.skip) {
        --browser.skip;
        return;
    }
    if (browser.count == 14) {
        browser.more = true;
        return;
    }
    size_t size = text_length(name);
    if (size >= sizeof(browser.name[0])) { return; }
    unsigned i = browser.count++;
    memcpy(browser.name[i], name, size + 1);
    browser.directory[i] = folder;
}
static unsigned folded(unsigned c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
static void search_entry(const char *name, bool directory, size_t bytes, void *context)
{
    for (const char *p = name; *p; ++p) {
        unsigned i = 0;
        while (browser.query[i] && p[i] && folded((unsigned char)p[i]) == folded((unsigned char)browser.query[i])) {
            ++i;
        }
        if (!browser.query[i]) {
            directory_entry(name, directory, bytes, context);
            return;
        }
    }
}
static void browser_list(void)
{
    browser.searching = browser.query_focus = browser.search_error = false;
    browser.query[0] = 0;
    browser.listing = true;
    browser.count = browser.highlight = 0;
    browser.more = false;
    browser.skip = 14 * browser.page;
    browser.bad_path = false;
    browser.selected[0] = 0;
    (void)kfree(browser.image.pixels);
    browser.image = (struct preview){0};
    (void)vfs_list(browser.cwd, directory_entry, NULL);
}
static void browser_search(void)
{
    browser.listing = true;
    browser.count = browser.highlight = 0;
    browser.skip = 14 * browser.page;
    browser.more = browser.search_error = false;
    browser.cursor = 2;
    browser.revision = vfs_v7_revision();
    if (!browser.query[0]) {
        (void)vfs_list(browser.cwd, directory_entry, NULL);
        browser.searching = false;
    } else if (vfs_on_v7(browser.cwd)) {
        browser.searching = true;
    } else {
        browser.searching = false;
        browser.search_error = vfs_list(browser.cwd, search_entry, NULL) != FS_OK;
    }
}

static void search_step(void)
{
    bool done = false;
    if (browser.revision != vfs_v7_revision() ||
        vfs_v7_dir_page(browser.cwd, &browser.cursor, 32, &done, search_entry, NULL) != FS_OK) {
        browser.search_error = true;
        done = true;
    }
    browser.searching = !done && !browser.more;
    damage(padded(files_rect));
}

static bool browser_open_path(const char *name)
{
    char path[RAMFS_PATH_MAX];
    bool folder;
    if (vfs_resolve(browser.cwd, name, path, &folder) != FS_OK) { return false; }
    browser.bad_path = false;
    (void)kfree(browser.image.pixels);
    browser.image = (struct preview){0};
    if (folder) {
        memcpy(browser.cwd, path, text_length(path) + 1);
        browser.page = 0;
        browser_list();
    } else {
        size_t bytes;
        browser.listing = false;
        browser.searching = browser.query_focus = false;
        browser.query[0] = browser.previous_selection[0] = 0;
        memcpy(browser.selected, path, text_length(path) + 1);
        if (!read_image(path, &browser.image)) {
            static const char hint[] = "PNG/BMP image: convert with imgview -raw OUT FILE";
            if (encoded_image(path)) {
                memcpy(browser.text, hint, sizeof(hint));
            } else if (vfs_read(path, 0, browser.text, sizeof(browser.text) - 1, &bytes) == FS_OK) {
                browser.text[bytes] = 0;
            } else {
                memcpy(browser.text, "Preview unavailable", 20);
            }
        }
    }
    return true;
}

static bool browser_key(int key)
{
    if (key == '/' && !browser.query_focus) {
        if (!browser.query[0]) { memcpy(browser.previous_selection, browser.selected, sizeof(browser.selected)); }
        browser.query_focus = true;
        browser.page = 0;
        browser_search();
    } else if (key == 27 && (browser.query_focus || browser.query[0])) {
        browser.page = 0;
        browser_list();
        if (browser.previous_selection[0]) { (void)browser_open_path(browser.previous_selection); }
        browser.previous_selection[0] = 0;
    } else if (browser.query_focus) {
        size_t n = text_length(browser.query);
        if (key == 13 || key == 10 || key == CONSOLE_KEY_DOWN) {
            browser.query_focus = false;
        } else if ((key == 8 || key == 127) && n) {
            browser.query[n - 1] = 0;
            browser.page = 0;
            browser_search();
        } else if (key >= 32 && key < 127 && n + 1 < sizeof(browser.query)) {
            browser.query[n] = (char)key;
            browser.query[n + 1] = 0;
            browser.page = 0;
            browser_search();
        }
    } else if (browser.listing && key == CONSOLE_KEY_UP) {
        if (browser.highlight) { --browser.highlight; }
    } else if (browser.listing && key == CONSOLE_KEY_DOWN) {
        if (browser.highlight + 1 < browser.count) { ++browser.highlight; }
    } else if (browser.listing &&
               ((key == CONSOLE_KEY_LEFT && browser.page) || (key == CONSOLE_KEY_RIGHT && browser.more))) {
        if (key == CONSOLE_KEY_LEFT) {
            --browser.page;
        } else {
            ++browser.page;
        }
        if (browser.query[0]) {
            browser_search();
        } else {
            browser_list();
        }
    } else if (browser.listing && browser.count && (key == 13 || key == 10)) {
        (void)browser_open_path(browser.name[browser.highlight]);
    } else {
        return false;
    }
    damage(padded(files_rect));
    return true;
}
static bool file_pointer(int x, int y)
{
    if (x >= FILES_BUTTON && x < FILES_BUTTON + 100 && y >= (int)desktop.mode.height - BAR) {
        browser.open = !browser.open;
        if (browser.open) {
            if (!browser.cwd[0]) { memcpy(browser.cwd, "/", 2); }
            browser_list();
        }
        return true;
    }
    if (!browser.open || x < FILE_X || x >= FILE_X + FILE_W || y < FILE_Y || y >= FILE_Y + FILE_H) { return false; }
    x -= FILE_X;
    y -= FILE_Y;
    if (y < TITLE && x >= FILE_W - 36) {
        browser.open = false;
        return true;
    }
    if (y >= TITLE && y < 53 && x < 55) {
        if (browser.listing) {
            char path[RAMFS_PATH_MAX];
            bool folder;
            if (vfs_resolve(browser.cwd, "..", path, &folder) == FS_OK && folder) {
                memcpy(browser.cwd, path, text_length(path) + 1);
            }
        }
        browser.page = 0;
        browser_list();
    } else if (browser.listing && y >= 57 && y < 57 + 23 * (int)browser.count) {
        unsigned i = (unsigned)(y - 57) / 23;
        (void)browser_open_path(browser.name[i]);
    } else if (browser.listing && y >= FILE_H - 36) {
        if (x < 100 && browser.page) {
            (void)browser_key(CONSOLE_KEY_LEFT);
        } else if (x > FILE_W - 75 && browser.more) {
            (void)browser_key(CONSOLE_KEY_RIGHT);
        }
    }
    return true;
}

static void blit(const struct window *window)
{
    const uint32_t *source = (const void *)(uintptr_t)window->physical;
    int x = window->x, y = window->y + TITLE;
    struct ui_rect clip = ui_intersect(desktop.clip, (struct ui_rect){x, y, window->width, window->height});
    if (!clip.w) { return; }
    for (int j = clip.y; j < clip.y + clip.h; ++j) {
        volatile uint32_t *dest = row(j);
        const uint32_t *line = source + (j - y) * WIDTH;
        for (int i = clip.x; i < clip.x + clip.w; ++i) { dest[i] = line[i - x]; }
    }
}

static void selection_paint(const struct window *w)
{
    unsigned columns = w->terminal.columns;
    unsigned first = desktop.selection_first, last = desktop.selection_last;
    if (first > last) {
        unsigned swap = first;
        first = last;
        last = swap;
    }
    for (unsigned r = first / columns; r <= last / columns; ++r) {
        unsigned left = r == first / columns ? first % columns : 0;
        unsigned end = r == last / columns ? last % columns + 1 : columns;
        rectangle(w->x + (int)left * 8, w->y + TITLE + (int)r * 16, (int)(end - left) * 8, 16, 0x5199f2, 98);
    }
}

static void draw_canvas(const struct ui *ui)
{
    struct ui_rect r = canvas_rect;
    if (desktop.settings.shadows) { ui_box(ui, (struct ui_rect){r.x + 8, r.y + 8, r.w, r.h}, 0x03050c, 155); }
    ui_box(ui, r, 0x1c2d42, 255);
    ui_box(ui, (struct ui_rect){r.x, r.y, r.w, TITLE}, 0x26548a, 255);
    vector_icon(ui, (struct ui_rect){r.x + 8, r.y + 5, 16, 16}, DESKTOP_CUBE, 0xaed6ff);
    title(r.x + 31, r.y + 9, "Cube3D");
    title(r.x + r.w - 20, r.y + 9, "X");
    if (!canvas.valid) {
        title(r.x + 12, r.y + 70, "Run cube3d in a terminal");
        return;
    }
    struct preview render = {canvas.front, {.width = CANVAS_WIDTH, .height = CANVAS_HEIGHT}};
    picture(&render, r.x + 8, r.y + TITLE + 8, CANVAS_WIDTH, CANVAS_HEIGHT);
}

static void draw(void)
{
    static const char *const labels[] = {"Terminal 1", "Terminal 2", "Terminal 3", "Terminal 4"};
    static const char *const short_labels[] = {"VT1", "VT2", "VT3", "VT4"};
    int w = (int)desktop.mode.width, h = (int)desktop.mode.height;
    struct ui ui = {desktop.clip, ui_rectangle, title};
    if (lock.active) {
        rectangle(0, 0, w, h, 0x111b29, 255);
        int x = clamp(w / 2 - 140, 8, w - 288), y = h / 2 - 46;
        title(x, y, "Session locked");
        title(x, y + 22, lock.account);
        title(x, y + 44, lock.denied ? "Try the account password again" : "Type password and press Enter");
        char marks[25];
        unsigned n = lock.used < 24 ? lock.used : 24;
        for (unsigned i = 0; i < n; ++i) { marks[i] = '*'; }
        marks[n] = 0;
        title(x, y + 66, marks);
        return;
    }
    for (int y = desktop.clip.y & ~31; y < desktop.clip.y + desktop.clip.h; y += 32) {
        unsigned shade = (unsigned)y * 24 / (unsigned)h;
        rectangle(0, y, w, 32, 0x16243c + shade * 0x010101, 255);
    }
    picture(&wallpaper, 0, 0, (unsigned)w, (unsigned)h);
    for (unsigned i = 0; i < WINDOWS; ++i) {
        unsigned slot = desktop.order[i];
        const struct window *window = &desktop.windows[slot];
        if (!visible(window_rect(window))) { continue; }
        int x = window->x, y = window->y;
        if (desktop.settings.shadows) {
            for (int edge = 4; edge <= 12; edge += 4) {
                rectangle(x + edge, y + edge, window->width + 4, window->height + TITLE + 4, 0x03050c, 70);
            }
        }
        rectangle(x - 1, y - 1, window->width + 2, window->height + TITLE + 2, 0x95b5d7, 188);
        rectangle(x, y, window->width, TITLE, slot == desktop.focus ? 0x26548a : 0x32465c, 255);
        title(x + 12, y + 9, labels[slot]);
        blit(window);
        if (desktop.selection && desktop.selection_vt == slot) { selection_paint(window); }
        rectangle(x + window->width - 8, y + TITLE + window->height - 8, 8, 8, 0x6689b3, 255);
    }
    rectangle(0, h - BAR, w, BAR, 0x101a29, 236);
    for (unsigned i = 0; i < WINDOWS; ++i) {
        int x = 12 + (int)i * tab_pitch;
        rectangle(x, h - BAR + 5, tab_pitch - 10, BAR - 10, i == desktop.focus ? 0x2d5a94 : 0x26374d, 255);
        vector_icon(&ui, (struct ui_rect){x + 8, h - BAR + 9, 18, 18}, DESKTOP_TERMINAL, 0xa9cff7);
        title(x + 32, h - BAR + 14, desktop.large_text || tab_pitch < 110 ? short_labels[i] : labels[i]);
    }
    rectangle(FILES_BUTTON, h - BAR + 5, 100, BAR - 10, browser.open ? 0x2d5a94 : 0x26374d, 255);
    vector_icon(&ui, (struct ui_rect){FILES_BUTTON + 9, h - BAR + 9, 18, 18}, DESKTOP_FOLDER, 0xf0c47a);
    title(FILES_BUTTON + 34, h - BAR + 14, "Files");
    (void)ui_button(
        &ui, (struct ui_rect){CUBE_BUTTON, h - BAR + 5, 100, BAR - 10}, desktop.large_text ? "" : "    Cube3D",
        canvas.open, -1, -1);
    vector_icon(&ui, (struct ui_rect){CUBE_BUTTON + 9, h - BAR + 9, 18, 18}, DESKTOP_CUBE, 0x9cf0db);
    (void)ui_button(
        &ui, (struct ui_rect){CONTROL_BUTTON, h - BAR + 5, 161, BAR - 10},
        desktop.large_text ? "" : "    Control Center", desktop.control, -1, -1);
    vector_icon(&ui, (struct ui_rect){CONTROL_BUTTON + 9, h - BAR + 9, 18, 18}, DESKTOP_SETTINGS, 0xbad7ff);
    if (desktop.large_text) {
        title(CUBE_BUTTON + 34, h - BAR + 14, "Cube");
        title(CONTROL_BUTTON + 34, h - BAR + 14, "Control");
    }
    if (browser.open && visible(padded(files_rect))) { draw_browser(&ui); }
    if (canvas.open && visible(padded(canvas_rect))) { draw_canvas(&ui); }
    if (desktop.control && visible(padded(control_bounds()))) {
        struct ui panel_ui = {desktop.clip, control_rectangle, control_title};
        panel_ui.clip.x -= control_shift();
        desktop_control_draw(&panel_ui, &desktop.settings);
    }
    if (browser.open && browser.bad_path) {
        (void)ui_dialog(&ui, files_dialog, "Cannot open path", "Clipboard path unavailable", -1, -1);
    }
    for (int j = 0; !desktop.gpu_cursor && j < 16; ++j) {
        int width = j < 11 ? 1 + j / 2 : (j < 14 ? 5 : 2);
        rectangle(desktop.x + 1, desktop.y + j + 1, width + 1, 1, 0, 208);
        rectangle(desktop.x, desktop.y + j, width, 1, 0xffffff, 255);
    }
}

bool fb_desktop_active(void) { return desktop.active; }

bool fb_desktop_start(void)
{
    if (desktop.active) { return true; }
    if (!framebuffer_device_mode(&desktop.mode) || desktop.mode.width < 320 || desktop.mode.height < 240) {
        return false;
    }
    int width = (int)desktop.mode.width, height = (int)desktop.mode.height;
    files_rect =
        (struct ui_rect){clamp(width - FILE_W - 12, 0, 220), clamp(height - FILE_H - BAR - 12, 0, 75), FILE_W, FILE_H};
    files_dialog = (struct ui_rect){files_rect.x + 36, files_rect.y + 65, 264, 82};
    canvas_rect = (struct ui_rect){
        clamp(width - CANVAS_WIDTH - 28, 0, 866), clamp(height - CANVAS_HEIGHT - TITLE - BAR - 28, 0, 374),
        CANVAS_WIDTH + 16, CANVAS_HEIGHT + TITLE + 16};
    tab_pitch = clamp((width - 405) / WINDOWS, 48, 131);
    size_t bytes = (size_t)desktop.mode.width * desktop.mode.height * 4;
    unsigned pages = (unsigned)((bytes + PAGE_SIZE - 1) / PAGE_SIZE);
    if (!page_alloc_run(pages, &desktop.composition)) { return false; }
    desktop.composition_pages = pages;
    if (!desktop_clip_start()) {
        fb_desktop_stop();
        return false;
    }
    for (unsigned i = 0; i < WINDOWS; ++i) {
        struct window *window = &desktop.windows[i];
        if (!page_alloc_run(PAGES, &window->physical)) {
            fb_desktop_stop();
            return false;
        }
        int screen_width = (int)desktop.mode.width, screen_height = (int)desktop.mode.height;
        window->width = clamp(screen_width - 32, 240, WIDTH) & ~7;
        window->height = clamp(screen_height - TITLE - BAR - 32, 128, HEIGHT) & ~15;
        struct fb_mode mode = {window->physical,         SURFACE_BYTES, (uint32_t)window->width,
                               (uint32_t)window->height, WIDTH * 4,     FB_XRGB8888};
        if (!fb_terminal_attach(&window->terminal, &mode, (void *)(uintptr_t)mode.base, window->cells, COLS * ROWS)) {
            fb_desktop_stop();
            return false;
        }
        fb_terminal_clear(&window->terminal);
        window->x = clamp(46 + 115 * (int)i, 0, screen_width - window->width);
        window->y = clamp(40 + 68 * (int)i, 0, screen_height - window->height - TITLE - BAR);
        window->terminal.damage = terminal_damage;
        window->terminal.damage_context = window;
        desktop.order[i] = (i + 1) % WINDOWS;
    }
    desktop.active = true;
    desktop.pending = CONSOLE_NO_INPUT;
    desktop.x = (int)desktop.mode.width / 2;
    desktop.y = (int)desktop.mode.height / 2;
    desktop.redraw_at = 0;
    desktop.focus = 0;
    desktop.settings = (struct desktop_settings){true, display_saved()};
    display_deadline = 0;
    desktop_control_reset();
    damage(screen());
    return true;
}

void fb_desktop_stop(void)
{
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
    if (desktop.gpu_cursor) { (void)virtio_gpu_cursor(0, 0, false); }
#endif
    display_deadline = 0;
    lock.active = false;
    lock.used = 0;
    crypto_wipe(lock.secret, sizeof(lock.secret));
    if (desktop.active) {
        last_canvas_frames = desktop.frames;
        last_desktop_pixels = desktop.painted_pixels;
        last_canvas_samples = desktop.canvas_sample_count;
        last_canvas_p95 = canvas_p95();
        last_refresh_hz = desktop.settings.refresh_hz;
    }
    desktop.active = false;
    for (unsigned i = 0; i < WINDOWS; ++i) {
        if (desktop.windows[i].physical) { (void)page_free_run(desktop.windows[i].physical, PAGES); }
    }
    if (desktop.composition) { (void)page_free_run(desktop.composition, desktop.composition_pages); }
    memset(&desktop, 0, sizeof(desktop));
    (void)kfree(browser.image.pixels);
    memset(&browser, 0, sizeof(browser));
    (void)kfree(canvas.front);
    (void)kfree(canvas.back);
    memset(&canvas, 0, sizeof(canvas));
    desktop_clip_stop();
}

void fb_desktop_service(void)
{
    if (!desktop.active) { return; }
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
    bool hardware = virtio_gpu_cursor((unsigned)desktop.x, (unsigned)desktop.y, !lock.active);
    if (hardware != desktop.gpu_cursor) {
        desktop.gpu_cursor = hardware;
        damage((struct ui_rect){desktop.x, desktop.y, 10, 17});
    }
#endif
    if (display_deadline && (int64_t)(timer_ticks() - display_deadline) >= 0) {
        desktop.settings.refresh_hz = display_previous;
        display_deadline = 0;
        damage(screen());
        console_write("Display preview expired; restored previous refresh limit.\n");
    }
    desktop_clip_poll();
    if (!lock.active && browser.open && browser.searching && timer_ticks() >= desktop.redraw_at) {
        struct desktop_identity previous = desktop_fs_enter();
        search_step();
        vfs_identity(previous.uid, previous.gid);
    }
    if (desktop.paste_at < desktop.paste_size) {
        desktop.paste_at += process_desktop_paste(
            desktop.paste_vt, desktop.paste + desktop.paste_at, desktop.paste_size - desktop.paste_at);
    }
    uint64_t now = timer_ticks();
    if (desktop.control && now >= desktop.refresh_at) {
        if (desktop_control_refresh()) { damage(padded(control_bounds())); }
        desktop.refresh_at = now + timer_frequency();
    }
    if (!desktop.dirty) { return; }
    if (now < desktop.redraw_at) { return; }
    struct ui_rect r;
    while (ui_tiles_take(&desktop.damage, screen(), &r)) {
        desktop.clip = r;
        draw();
        for (int y = r.y; y < r.y + r.h; ++y) {
            const volatile uint32_t *source = row(y) + r.x;
            uintptr_t target = (uintptr_t)(desktop.mode.base + (uint64_t)y * desktop.mode.stride);
            if (desktop.mode.format == FB_RGB565) {
                volatile uint16_t *out = (volatile uint16_t *)target + r.x;
                for (int x = 0; x < r.w; ++x) { out[x] = (uint16_t)fb_pixel_color(FB_RGB565, source[x]); }
            } else if (desktop.mode.format == FB_XBGR8888 || desktop.mode.format == FB_ABGR8888) {
                volatile uint32_t *out = (volatile uint32_t *)target + r.x;
                for (int x = 0; x < r.w; ++x) { out[x] = fb_pixel_color(desktop.mode.format, source[x]); }
            } else {
                memcpy((void *)(target + (size_t)r.x * 4), (const void *)source, (size_t)r.w * 4);
            }
        }
        desktop.painted_pixels += (uint64_t)r.w * (unsigned)r.h;
    }
    __asm__ volatile("dsb sy" ::: "memory");
    if (desktop.canvas_frame_at) {
        uint64_t frequency = timer_frequency();
        uint64_t elapsed = timer_ticks() - desktop.canvas_frame_at;
        desktop.canvas_latency[desktop.canvas_sample_next] = (unsigned)(elapsed * 1000 / frequency);
        if (desktop.canvas_sample_count < 64) { ++desktop.canvas_sample_count; }
        desktop.canvas_sample_next = (desktop.canvas_sample_next + 1) % 64;
        desktop.canvas_frame_at = 0;
    }
    ++desktop.frames;
    desktop.dirty = false;
    framebuffer_present();
    desktop.redraw_at = timer_ticks() + timer_frequency() / desktop.settings.refresh_hz;
}

void fb_desktop_focus(unsigned focus)
{
    if (!desktop.active || focus >= WINDOWS || desktop.focus == focus) { return; }
    damage(window_rect(&desktop.windows[desktop.focus]));
    damage(window_rect(&desktop.windows[focus]));
    damage(bar());
    for (unsigned i = 0; i < WINDOWS; ++i) {
        if (desktop.order[i] == focus) {
            for (; i + 1 < WINDOWS; ++i) { desktop.order[i] = desktop.order[i + 1]; }
            break;
        }
    }
    desktop.order[WINDOWS - 1] = focus;
    desktop.focus = focus;
}

static void select(unsigned slot)
{
    if (slot == desktop.focus) { return; }
    fb_desktop_focus(slot);
    desktop.pending = CONSOLE_KEY_VT1 + (int)slot;
}

int fb_desktop_cycle(bool reverse)
{
    if (!desktop.active || lock.active) { return CONSOLE_NO_INPUT; }
    if (browser.open) {
        browser.open = false;
        damage(padded(files_rect));
    }
    if (desktop.control) {
        desktop.control = false;
        damage(padded(control_bounds()));
    }
    unsigned next = (desktop.focus + (reverse ? WINDOWS - 1 : 1)) % WINDOWS;
    fb_desktop_focus(next);
    return CONSOLE_KEY_VT1 + (int)next;
}

static void resize(struct window *window, int width, int height)
{
    struct fb_terminal *term = &window->terminal;
    width &= ~7;
    height &= ~15;
    if (width == window->width && height == window->height) { return; }
    damage(window_rect(window));
    if (desktop.selection_vt == desktop.focus) { desktop.selection = desktop.selecting = false; }
    unsigned columns = (unsigned)width / 8, rows = (unsigned)height / 16;
    unsigned copy = columns < term->columns ? columns : term->columns;
    for (unsigned y = 0; y < rows; ++y) {
        fb_cell *dst = resize_cells + y * columns;
        for (unsigned x = 0; x < columns; ++x) { dst[x] = ' ' | 15u << 21; }
        if (y < term->rows) {
            const fb_cell *src = term->cells + ((term->top + y) % term->rows) * term->columns;
            memcpy(dst, src, copy * sizeof(*dst));
        }
    }
    memcpy(term->cells, resize_cells, (size_t)columns * rows * sizeof(fb_cell));
    term->columns = columns;
    term->rows = rows;
    term->top = 0;
    term->x = (unsigned)clamp((int)term->x, 0, (int)columns - 1);
    term->y = (unsigned)clamp((int)term->y, 0, (int)rows - 1);
    term->saved_x = term->x;
    term->saved_y = term->y;
    term->wrap = false;
    term->mode.width = (unsigned)width;
    term->mode.height = (unsigned)height;
    window->width = width;
    window->height = height;
    fb_terminal_repaint(term);
    damage(window_rect(window));
    process_desktop_size(desktop.focus, columns, rows);
}

static unsigned cell_at(const struct window *w, int x, int y)
{
    const struct fb_terminal *t = &w->terminal;
    unsigned col = (unsigned)clamp((x - w->x) / 8, 0, (int)t->columns - 1);
    unsigned row_number = (unsigned)clamp((y - w->y - TITLE) / 16, 0, (int)t->rows - 1);
    return row_number * t->columns + col;
}

static char *pointer_coordinate(char *out, unsigned value)
{
    if (value >= 100) { *out++ = (char)('0' + value / 100); }
    if (value >= 10) { *out++ = (char)('0' + value / 10 % 10); }
    *out++ = (char)('0' + value % 10);
    return out;
}

static void terminal_mouse(unsigned slot, unsigned code, unsigned cell, unsigned columns, char action)
{
    char sequence[18] = {'\033', '[', '<'};
    char *end = pointer_coordinate(sequence + 3, code);
    *end++ = ';';
    end = pointer_coordinate(end, cell % columns + 1);
    *end++ = ';';
    end = pointer_coordinate(end, cell / columns + 1);
    *end++ = action;
    (void)process_desktop_paste(slot, sequence, (unsigned)(end - sequence));
}

static bool terminal_pointer(int x, int y, unsigned buttons, unsigned changed, int wheel)
{
    if (desktop.control || browser.open || y >= (int)desktop.mode.height - BAR || desktop.dragging ||
        desktop.resizing || desktop.selecting) {
        return false;
    }
    for (unsigned i = WINDOWS; i > 0; --i) {
        unsigned slot = desktop.order[i - 1];
        const struct window *window = &desktop.windows[slot];
        if (x < window->x || x >= window->x + window->width || y < window->y ||
            y >= window->y + TITLE + window->height) {
            continue;
        }
        const struct fb_terminal *term = &window->terminal;
        if (!term->mouse_click || !term->mouse_sgr || y < window->y + TITLE ||
            (x >= window->x + window->width - 10 && y >= window->y + TITLE + window->height - 10)) {
            return false;
        }
        unsigned cell = cell_at(window, x, y);
        const unsigned codes[] = {0, 2, 1}; /* USB left/right/middle to SGR button numbers. */
        for (unsigned b = 0; b < 3; ++b) {
            unsigned mask = 1u << b;
            if (!(changed & mask)) { continue; }
            terminal_mouse(slot, codes[b], cell, term->columns, (buttons & mask) ? 'M' : 'm');
            if (buttons & mask) { select(slot); }
        }
        unsigned repetitions = (unsigned)clamp(wheel < 0 ? -wheel : wheel, 0, 8);
        for (unsigned i = 0; i < repetitions; ++i) {
            terminal_mouse(slot, wheel > 0 ? 64 : 65, cell, term->columns, 'M');
        }
        return true;
    }
    return false;
}

static bool panel_pointer(int x, int y)
{
    if (ui_contains(bar(), x, y)) {
        if (x >= CONTROL_BUTTON && x < CONTROL_BUTTON + 161) {
            desktop.control = !desktop.control;
            if (desktop.control) { (void)desktop_control_refresh(); }
            damage(padded(control_bounds()));
            damage(bar());
            return true;
        }
        if (x >= CUBE_BUTTON && x < CUBE_BUTTON + 100) {
            canvas.open = !canvas.open;
            damage(padded(canvas_rect));
            damage(bar());
            return true;
        }
    }
    if (desktop.control) {
        desktop_control_terminal(desktop.focus);
        bool shadows = desktop.settings.shadows;
        unsigned refresh = desktop.settings.refresh_hz;
        if (desktop_control_click(x - control_shift(), y, &desktop.settings, &desktop.control)) {
            if (desktop_control_take_lock()) { desktop_lock(); }
            if (refresh != desktop.settings.refresh_hz) { display_preview(refresh); }
            if (shadows != desktop.settings.shadows) {
                damage(screen());
            } else {
                damage(padded(control_bounds()));
                damage(bar());
            }
            return true;
        }
    }
    if (canvas.open && ui_contains(canvas_rect, x, y)) {
        if (y < canvas_rect.y + TITLE && x > canvas_rect.x + canvas_rect.w - 32) {
            canvas.open = false;
            damage(bar());
            damage(padded(canvas_rect));
        }
        return true;
    }
    if (file_pointer(x, y)) {
        damage(padded(files_rect));
        damage(bar());
        return true;
    }
    return false;
}

static struct ui_rect cursor(void) { return (struct ui_rect){desktop.x, desktop.y, 10, 17}; }

static unsigned selection_character(unsigned char *out, unsigned room, uint32_t cp)
{
    unsigned bytes = cp < 0x80 ? 1 : cp < 0x800 ? 2 : cp < 0x10000 ? 3 : 4;
    if (room < bytes) { return 0; }
    if (bytes == 1) {
        *out = (unsigned char)cp;
        return 1;
    }
    for (unsigned i = bytes - 1; i > 0; --i) {
        out[i] = (unsigned char)(0x80 | (cp & 63));
        cp >>= 6;
    }
    static const unsigned char prefix[] = {0, 0, 0xc0, 0xe0, 0xf0};
    out[0] = (unsigned char)(prefix[bytes] | cp);
    return bytes;
}

static void copy_selection(void)
{
    if (browser.open && !desktop.control) {
        const char *path = browser.selected[0] ? browser.selected : browser.cwd;
        (void)desktop_clip_set_typed(CLIP_FILE_PATH, path, text_length(path));
        return;
    }
    if (!desktop.selection || desktop.selection_vt != desktop.focus) { return; }
    const struct fb_terminal *t = &desktop.windows[desktop.focus].terminal;
    unsigned first = desktop.selection_first, last = desktop.selection_last, n = 0;
    if (first > last) {
        unsigned swap = first;
        first = last;
        last = swap;
    }
    unsigned char text[CLIP_CAPACITY];
    for (unsigned i = first; i <= last && n < sizeof(text); ++i) {
        uint32_t cp = fb_terminal_codepoint(t, i % t->columns, i / t->columns);
        unsigned encoded = selection_character(text + n, (unsigned)sizeof(text) - n, cp ? cp : ' ');
        if (!encoded) { break; }
        n += encoded;
        if ((i + 1) % t->columns == 0 && i < last && n < sizeof(text)) {
            while (n && text[n - 1] == ' ') { --n; }
            text[n++] = '\n';
        }
    }
    while (n && text[n - 1] == ' ') { --n; }
    (void)desktop_clip_set(text, n);
}

static void canvas_event(struct canvas_input event)
{
    const unsigned capacity = sizeof(canvas.events) / sizeof(*canvas.events);
    if (canvas.count) {
        unsigned index = (canvas.head + canvas.count - 1) % capacity;
        struct canvas_input *last = &canvas.events[index];
        if (event.kind == CANVAS_POINTER && last->kind == CANVAS_POINTER && last->buttons == event.buttons) {
            *last = event;
            canvas.queued_at[index] = timer_ticks();
            return;
        }
    }
    if (canvas.count == capacity) {
        canvas.head = (canvas.head + 1) % capacity;
        --canvas.count;
    }
    unsigned index = (canvas.head + canvas.count++) % capacity;
    canvas.events[index] = event;
    canvas.queued_at[index] = timer_ticks();
}
bool fb_desktop_backtab(void)
{
    if (!desktop.active || lock.active || !canvas.open || !canvas.input || !canvas.focus) { return false; }
    canvas_event((struct canvas_input){.kind = CANVAS_KEY, .key = CANVAS_BACKTAB});
    return true;
}

static bool desktop_key(int key)
{
    if (lock.active) {
        lock_key(key);
        return true;
    }
    if (key == DESKTOP_LOCK) {
        desktop_lock();
        return true;
    }
    if (key == DESKTOP_SCALE) {
        desktop.large_text = !desktop.large_text;
        damage(screen());
        return true;
    }
    if (key == DESKTOP_FILES) {
        desktop.control = false;
        canvas.focus = false;
        browser.open = !browser.open;
        if (browser.open) {
            if (!browser.cwd[0]) { memcpy(browser.cwd, "/", 2); }
            browser.page = 0;
            browser_list();
        }
        damage(screen());
        return true;
    }
    if (key == DESKTOP_CONTROL) {
        desktop.control = !desktop.control;
        desktop_control_terminal(desktop.focus);
        if (desktop.control) { (void)desktop_control_refresh(); }
        damage(screen());
        return true;
    }
    if (display_deadline && (key == 13 || key == 10 || key == 27)) {
        (void)display_confirm(key != 27);
        if (key == 27 && desktop.control) {
            desktop.control = false;
            damage(padded(control_bounds()));
            damage(bar());
        }
        return true;
    }
    if (key >= CONSOLE_KEY_VT1 && key <= CONSOLE_KEY_VT4) { return false; }
    if (browser.open && browser.bad_path) {
        if (key == 27 || key == '\r' || key == '\n') {
            browser.bad_path = false;
            damage(files_dialog);
        }
        return true;
    }
    if (browser.open && !desktop.control && !canvas.focus && browser_key(key)) { return true; }
    if (canvas.open && canvas.input && (canvas.focus || key == 12)) {
        canvas.focus = true;
        canvas_event((struct canvas_input){.kind = CANVAS_KEY, .key = key});
        return true;
    }
    if (key == DESKTOP_COPY) {
        copy_selection();
        return true;
    }
    if (key == DESKTOP_PASTE) {
        unsigned char text[CLIP_CAPACITY + 1];
        unsigned n = desktop_clip_get(text, CLIP_CAPACITY);
        if (desktop.control) {
            desktop_control_terminal(desktop.focus);
            for (unsigned i = 0; i < n; ++i) {
                if (text[i] >= 32) { (void)desktop_control_key(text[i]); }
            }
            damage(padded(control_bounds()));
        } else if (browser.open) {
            text[n] = 0;
            browser.bad_path = !(n && n < RAMFS_PATH_MAX && browser_open_path((const char *)text));
            damage(padded(files_rect));
        } else if (desktop.paste_at == desktop.paste_size) {
            for (unsigned i = 0; i < n; ++i) { desktop.paste[i] = text[i] < 32 ? ' ' : text[i]; }
            desktop.paste_vt = desktop.focus;
            desktop.paste_at = 0;
            desktop.paste_size = n;
        }
        return true;
    }
    if (!desktop.control) { return false; }
    desktop_control_terminal(desktop.focus);
    if (key == 27) {
        desktop.control = false;
        damage(bar());
    } else if (!desktop_control_key(key)) {
        return true;
    }
    damage(padded(control_bounds()));
    return true;
}

bool fb_desktop_key(int key)
{
    if (!desktop.active) { return false; }
    struct desktop_identity previous = desktop_fs_enter();
    bool consumed = desktop_key(key);
    vfs_identity(previous.uid, previous.gid);
    return consumed;
}

static void desktop_pointer(int x, int y, bool absolute, unsigned buttons, int wheel, int zoom)
{
    if (lock.active) {
        desktop.buttons = buttons;
        return;
    }
    int w = (int)desktop.mode.width, h = (int)desktop.mode.height;
    struct ui_rect old_cursor = cursor();
    desktop.x = clamp(absolute ? x * (w - 1) / 32767 : desktop.x + x, 0, w - 1);
    desktop.y = clamp(absolute ? y * (h - 1) / 32767 : desktop.y + y, 0, h - 1);
    x = desktop.x;
    y = desktop.y;
    if (!desktop.gpu_cursor && (x != old_cursor.x || y != old_cursor.y)) {
        damage(old_cursor);
        damage(cursor());
    }
    unsigned changed = desktop.buttons ^ buttons;
    desktop.buttons = buttons;
    bool down = (buttons & 1) != 0;
    if (browser.open && browser.bad_path) {
        if (!down && (changed & 1) && ui_dialog(NULL, files_dialog, NULL, NULL, x, y)) {
            browser.bad_path = false;
            damage(files_dialog);
        }
        desktop.pressed = down;
        return;
    }
    if (canvas.open && canvas.input) {
        int cx = x - canvas_rect.x - 8, cy = y - canvas_rect.y - TITLE - 8;
        bool inside = cx >= 0 && cx < CANVAS_WIDTH && cy >= 0 && cy < CANVAS_HEIGHT;
        if (inside && (wheel || zoom)) {
            canvas_event((struct canvas_input){
                .kind = zoom ? CANVAS_ZOOM : CANVAS_SCROLL, .x = cx, .y = cy, .key = zoom ? zoom : wheel});
            if (!changed && !down) { return; }
            wheel = zoom = 0;
        }
        if (down && (changed & 1)) { canvas.focus = inside; }
        if (canvas.focus && (inside || desktop.pressed)) {
            canvas_event((struct canvas_input){
                .kind = CANVAS_POINTER,
                .buttons = buttons,
                .x = clamp(cx, 0, CANVAS_WIDTH - 1),
                .y = clamp(cy, 0, CANVAS_HEIGHT - 1)});
            desktop.pressed = down;
            return;
        }
    }
    if (zoom && desktop.large_text != (zoom > 0)) {
        desktop.large_text = zoom > 0;
        damage(screen());
    }
    if (wheel && browser.open && browser.listing && ui_contains(files_rect, x, y)) {
        (void)browser_key(wheel < 0 ? CONSOLE_KEY_RIGHT : CONSOLE_KEY_LEFT);
    }
    if ((changed || wheel) && terminal_pointer(x, y, buttons, changed, wheel)) {
        desktop.pressed = down;
        return;
    }
    if (down && !desktop.pressed) {
        if (desktop.selection) {
            damage(window_rect(&desktop.windows[desktop.selection_vt]));
            desktop.selection = false;
        }
        if (panel_pointer(x, y)) {
            desktop.dragging = desktop.resizing = desktop.selecting = false;
        } else if (y >= h - BAR && x >= 12 && x < 12 + tab_pitch * WINDOWS) {
            select((unsigned)(x - 12) / (unsigned)tab_pitch);
        } else
            for (unsigned i = WINDOWS; i > 0; --i) {
                unsigned slot = desktop.order[i - 1];
                struct window *window = &desktop.windows[slot];
                if (x < window->x || x >= window->x + window->width || y < window->y ||
                    y >= window->y + window->height + TITLE) {
                    continue;
                }
                select(slot);
                desktop.dragging = y < window->y + TITLE;
                desktop.resizing = x >= window->x + window->width - 10 && y >= window->y + TITLE + window->height - 10;
                desktop.drag_x = x - window->x;
                desktop.drag_y = y - window->y;
                if (!desktop.dragging && !desktop.resizing) {
                    desktop.selection_vt = slot;
                    desktop.selecting = desktop.selection = true;
                    desktop.selection_first = desktop.selection_last = cell_at(window, x, y);
                    damage(window_rect(window));
                }
                break;
            }
    }
    if (down && desktop.dragging) {
        struct window *window = &desktop.windows[desktop.focus];
        damage(window_rect(window));
        window->x = clamp(x - desktop.drag_x, 0, w - window->width);
        window->y = clamp(y - desktop.drag_y, 0, h - TITLE - BAR - window->height);
        damage(window_rect(window));
    }
    if (down && desktop.resizing) {
        struct window *window = &desktop.windows[desktop.focus];
        resize(
            window, clamp(x - window->x + 1, 240, clamp(w - window->x, 240, WIDTH)),
            clamp(y - window->y - TITLE + 1, 128, clamp(h - BAR - window->y - TITLE, 128, HEIGHT)));
    }
    if (desktop.selecting) {
        const struct window *window = &desktop.windows[desktop.selection_vt];
        unsigned end = cell_at(window, x, y);
        if (end != desktop.selection_last) {
            desktop.selection_last = end;
            damage(window_rect(window));
        }
    }
    if (!down) { desktop.dragging = desktop.resizing = desktop.selecting = false; }
    desktop.pressed = down;
}

void fb_desktop_pointer(int x, int y, bool absolute, unsigned buttons, int wheel)
{
    if (!desktop.active) { return; }
    struct desktop_identity previous = desktop_fs_enter();
    desktop_pointer(x, y, absolute, buttons, wheel, 0);
    vfs_identity(previous.uid, previous.gid);
}

void fb_desktop_gesture(const struct input_gesture *gesture)
{
    if (!desktop.active || lock.active) { return; }
    struct desktop_identity previous = desktop_fs_enter();
    if (gesture->tap) {
        ++desktop.touch_taps;
        desktop_pointer(gesture->x, gesture->y, true, 1, 0, 0);
    }
    if (gesture->wheel) { ++desktop.touch_scrolls; }
    if (gesture->zoom) { ++desktop.touch_pinches; }
    desktop_pointer(gesture->x, gesture->y, true, 0, gesture->wheel, gesture->zoom);
    vfs_identity(previous.uid, previous.gid);
}

int fb_desktop_focus_key(void)
{
    if (!desktop.active || lock.active) { return CONSOLE_NO_INPUT; }
    int key = desktop.pending;
    desktop.pending = CONSOLE_NO_INPUT;
    return key;
}

void fb_desktop_output(unsigned vt, char c)
{
    if (vt == WINDOWS) { vt = desktop.focus; }
    if (vt < WINDOWS) { fb_terminal_putc(&desktop.windows[vt].terminal, c); }
}
void fb_desktop_clear(unsigned vt)
{
    if (vt == WINDOWS) { vt = desktop.focus; }
    if (vt < WINDOWS) { fb_terminal_clear(&desktop.windows[vt].terminal); }
}
bool fb_desktop_size(unsigned *columns, unsigned *rows)
{
    *columns = desktop.windows[desktop.focus].terminal.columns;
    *rows = desktop.windows[desktop.focus].terminal.rows;
    return true;
}

enum fs_result fb_desktop_canvas_write(uint64_t owner, uint64_t offset, const void *data, size_t bytes, size_t *written)
{
    if (!desktop.active || !canvas.owner) { return FS_NOT_READY; }
    if (canvas.owner != owner) { return FS_ACCESS; }
    size_t expected =
        canvas_region.width ? canvas_region.width * canvas_region.height * sizeof(uint32_t) : CANVAS_BYTES;
    if (offset != canvas.staged || bytes > expected - canvas.staged) { return FS_BAD_ARGUMENT; }
    memcpy((unsigned char *)canvas.back + canvas.staged, data, bytes);
    canvas.staged += bytes;
    *written = bytes;
    return FS_OK;
}

enum fs_result fb_desktop_canvas_ioctl(uint64_t owner, unsigned request, void *data, size_t bytes)
{
    if (!desktop.active) { return FS_NOT_READY; }
    if (!process_desktop_client(owner)) { return FS_ACCESS; }
    if (request == UOS_IOCTL_CANVAS_INPUT) {
        if (bytes != sizeof(struct canvas_input) || !data) { return FS_BAD_ARGUMENT; }
        if (canvas.owner != owner) { return FS_ACCESS; }
        canvas.input = true;
        if (lock.active) { return FS_AGAIN; }
        if (!canvas.count) { return FS_AGAIN; }
        *(struct canvas_input *)data = canvas.events[canvas.head];
        canvas.input_at = canvas.queued_at[canvas.head];
        canvas.head = (canvas.head + 1) % (sizeof(canvas.events) / sizeof(*canvas.events));
        --canvas.count;
        return FS_OK;
    }
    if (request == UOS_IOCTL_CANVAS_REGION) {
        if (canvas.owner != owner) { return FS_ACCESS; }
        if (!canvas.valid || bytes != sizeof(struct canvas_region) || !data) { return FS_BAD_ARGUMENT; }
        const struct canvas_region *region = data;
        if (region->x >= CANVAS_WIDTH || region->y >= CANVAS_HEIGHT || !region->width ||
            region->width > CANVAS_WIDTH - region->x || !region->height || region->height > CANVAS_HEIGHT - region->y) {
            return FS_BAD_ARGUMENT;
        }
        canvas_region = *region;
        canvas.staged = 0;
        return FS_OK;
    }
    if (bytes) { return FS_BAD_ARGUMENT; }
    if (request == UOS_IOCTL_CANVAS_BEGIN) {
        if (canvas.owner && canvas.owner != owner) { return FS_BUSY; }
        if (!canvas.front) {
            uint32_t *front = kvmalloc(CANVAS_BYTES), *back = kvmalloc(CANVAS_BYTES);
            if (!front || !back) {
                (void)kfree(front);
                (void)kfree(back);
                return FS_NO_MEMORY;
            }
            canvas.front = front;
            canvas.back = back;
        }
        canvas.owner = owner;
        canvas.staged = 0;
        canvas_region = (struct canvas_region){0};
        if (!canvas.open) {
            canvas.open = true;
            damage(padded(canvas_rect));
            damage(bar());
        }
        return FS_OK;
    }
    if (request != UOS_IOCTL_CANVAS_PRESENT) { return FS_BAD_ARGUMENT; }
    if (canvas.owner != owner) { return FS_ACCESS; }
    struct ui_rect affected;
    if (canvas_region.width) {
        unsigned x = canvas_region.x, y = canvas_region.y, w = canvas_region.width, h = canvas_region.height;
        if (canvas.staged != w * h * sizeof(uint32_t)) { return FS_BAD_ARGUMENT; }
        for (unsigned row = 0; row < h; ++row) {
            memcpy(canvas.front + (y + row) * CANVAS_WIDTH + x, canvas.back + row * w, w * sizeof(uint32_t));
        }
        affected = (struct ui_rect){canvas_rect.x + 8 + x, canvas_rect.y + TITLE + 8 + y, w, h};
        canvas_region = (struct canvas_region){0};
        canvas.staged = 0;
    } else {
        if (canvas.staged != CANVAS_BYTES) { return FS_BAD_ARGUMENT; }
        uint32_t *old = canvas.front;
        canvas.front = canvas.back;
        canvas.back = old;
        canvas.valid = true;
        canvas.staged = 0;
        affected = (struct ui_rect){canvas_rect.x + 8, canvas_rect.y + TITLE + 8, CANVAS_WIDTH, CANVAS_HEIGHT};
    }
    if (canvas.open) {
        damage(affected);
        if (!desktop.canvas_frame_at) { desktop.canvas_frame_at = canvas.input_at; }
    }
    canvas.input_at = 0;
    return FS_OK;
}

void fb_desktop_canvas_release(uint64_t owner)
{
    if (canvas.owner == owner) {
        canvas.owner = 0;
        canvas.staged = 0;
        canvas.head = canvas.count = 0;
        canvas.input = canvas.focus = false;
        canvas.input_at = 0;
        canvas_region = (struct canvas_region){0};
    }
}

bool fb_desktop_command(const char *line)
{
    static const char account_command[] = "desktop lock-account ";
    if (starts(line, account_command)) {
        struct uos_credentials credentials;
        const char *name = line + sizeof(account_command) - 1;
        size_t n = text_length(name);
        if (n && n < sizeof(lock.account) && accounts_lookup(name, &credentials)) {
            memcpy(lock.account, name, n + 1);
            console_write("Desktop unlock account enrolled for this boot.\n");
        } else {
            console_write("Specify an existing local account.\n");
        }
        return true;
    }
    if (equal(line, "desktop lock")) {
        if (desktop.active) { desktop_lock(); }
        return true;
    }
    if (equal(line, "desktop scale large") || equal(line, "desktop scale normal")) {
        desktop.large_text = equal(line, "desktop scale large");
        damage(screen());
        return true;
    }
    if (equal(line, "display info")) {
        struct fb_mode mode;
        if (framebuffer_device_mode(&mode)) {
            console_write("Native framebuffer ");
            console_u64(mode.width);
            console_putc('x');
            console_u64(mode.height);
            console_write("; compositor refresh limits 15 30 60 Hz\n");
        }
        console_write("Saved refresh limit=");
        console_u64(display_saved());
        console_write("\n");
        return true;
    }
    if (equal(line, "display keep") || equal(line, "display revert")) {
        if (display_deadline) {
            (void)display_confirm(equal(line, "display keep"));
        } else {
            console_write("No display preview pending.\n");
        }
        return true;
    }
    unsigned refresh = equal(line, "display preview 15") ? 15
        : equal(line, "display preview 30")              ? 30
        : equal(line, "display preview 60")              ? 60
                                                         : 0;
    if (refresh) {
        if (desktop.active) {
            unsigned previous = desktop.settings.refresh_hz;
            desktop.settings.refresh_hz = refresh;
            display_preview(previous);
        } else {
            console_write("Start desktop on first.\n");
        }
        return true;
    }
    static const char command[] = "desktop wallpaper ";
    if (starts(line, command)) {
        const char *path = line + sizeof(command) - 1;
        if (equal(path, "off")) {
            (void)kfree(wallpaper.pixels);
            wallpaper = (struct preview){0};
            damage(screen());
        } else {
            char resolved[RAMFS_PATH_MAX];
            bool folder;
            bool ok = vfs_resolve("/", path, resolved, &folder) == FS_OK && !folder && read_image(resolved, &wallpaper);
            if (ok) { damage(screen()); }
            console_write(ok ? "Desktop wallpaper loaded.\n" : "Desktop wallpaper unavailable.\n");
        }
        return true;
    }
    if (equal(line, "desktop stats")) {
        console_write("Desktop frames=");
        console_u64(desktop.active ? desktop.frames : last_canvas_frames);
        console_write(" pixels=");
        console_u64(desktop.active ? desktop.painted_pixels : last_desktop_pixels);
        console_write(" refresh_hz=");
        console_u64(desktop.active ? desktop.settings.refresh_hz : last_refresh_hz);
        console_write(" canvas_samples=");
        console_u64(desktop.active ? desktop.canvas_sample_count : last_canvas_samples);
        console_write(" canvas_p95_ms=");
        console_u64(desktop.active ? canvas_p95() : last_canvas_p95);
        console_write(" touch_taps=");
        console_u64(desktop.touch_taps);
        console_write(" touch_scrolls=");
        console_u64(desktop.touch_scrolls);
        console_write(" touch_pinches=");
        console_u64(desktop.touch_pinches);
        console_write("\n");
        return true;
    }
    if (equal(line, "desktop off")) {
        fb_desktop_stop();
        framebuffer_console_refresh();
        return true;
    }
    static const char login_command[] = "desktop login ";
    bool login = starts(line, login_command), preview = equal(line, "desktop on");
    if (!preview && !login && !equal(line, "desktop")) { return false; }
    struct uos_credentials credentials;
    const char *account = login ? line + sizeof(login_command) - 1 : NULL;
    if (login) {
        unsigned char password[UOS_PASSWORD_MAX];
        size_t bytes = 0;
        console_write("Password: ");
        bool accepted = console_read_secret(password, sizeof(password), &bytes) &&
            accounts_authenticate(account, password, bytes, &credentials);
        crypto_wipe(password, sizeof(password));
        console_write("\n");
        if (!accepted) {
            console_write("Desktop authentication failed.\n");
            return true;
        }
    }
    if (!fb_desktop_start()) {
        console_write("Desktop requires a mapped framebuffer of at least 320x240 and sufficient RAM.\n");
        return true;
    }
    xhci_desktop_input();
    if (preview) {
        fb_desktop_service();
        console_write(framebuffer_qemu_ramfb() ? "QEMU desktop active.\n" : "Framebuffer desktop active.\n");
        return true;
    }
    if (login) {
        desktop.uid = credentials.uid;
        desktop.gid = credentials.gid;
        memcpy(lock.account, account, text_length(account) + 1);
        console_write("Desktop account authenticated.\n");
    }
    (void)process_shell_desktop_as(login ? &credentials : NULL);
    fb_desktop_stop();
    framebuffer_console_refresh();
    return true;
}
