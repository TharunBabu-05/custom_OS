#include "image_decode.h"
#include "image_raw.h"
#include "gui_client.h"
#include "text_io.h"
#include "native_dev.h"
#include "utf8.h"

static void *reserve(size_t bytes)
{
    if (!bytes) { return NULL; }
    int64_t address = uos_mmap(NULL, bytes, UOS_READ | UOS_WRITE, UOS_MAP_ANON | UOS_MAP_PRIVATE, 0, 0);
    return address > 0 ? (void *)(uintptr_t)address : NULL;
}
static uint32_t to_pixel(uint32_t p, unsigned format)
{
    unsigned a = p >> 24, r = (p >> 16 & 255) * a / 255, g = (p >> 8 & 255) * a / 255, b = (p & 255) * a / 255;
    if (!format) { return (r >> 3) << 11 | (g >> 2) << 5 | b >> 3; }
    if (format >= 3) {
        unsigned temp = r;
        r = b;
        b = temp;
    }
    return 0xff000000u | r << 16 | g << 8 | b;
}
static bool
paint(unsigned fd, const struct uos_fb_mode *mode, const struct image_info *image, const uint32_t *data, bool cover)
{
    unsigned w = mode->width, h = mode->height, bpp = mode->format ? 4 : 2;
    if (!w || !h || w > 8192 || h > 8192 || mode->format > 4 || mode->stride < w * bpp) { return false; }
    unsigned dw = w, dh = h;
    bool wide = (uint64_t)image->width * h > (uint64_t)image->height * w;
    if (wide != cover) {
        dh = (unsigned)((uint64_t)image->height * w / image->width);
    } else {
        dw = (unsigned)((uint64_t)image->width * h / image->height);
    }
    if (!dw) { dw = 1; }
    if (!dh) { dh = 1; }
    int left = ((int)w - (int)dw) / 2, top = ((int)h - (int)dh) / 2;
    for (unsigned y = 0; y < h; ++y) {
        if (uos_nfd_seek(fd, (int64_t)y * mode->stride, UOS_SEEK_SET) < 0) { return false; }
        int sy = (int)y - top;
        for (unsigned x = 0; x < w;) {
            unsigned char row[512];
            unsigned count = w - x < sizeof(row) / bpp ? w - x : sizeof(row) / bpp;
            for (unsigned i = 0; i < count; ++i) {
                int sx = (int)(x + i) - left;
                uint32_t p = 0xff000000;
                if (sx >= 0 && sy >= 0 && (unsigned)sx < dw && (unsigned)sy < dh) {
                    unsigned yy = (unsigned)((uint64_t)sy * image->height / dh);
                    unsigned xx = (unsigned)((uint64_t)sx * image->width / dw);
                    p = data[(size_t)yy * image->width + xx];
                }
                p = to_pixel(p, mode->format);
                for (unsigned j = 0; j < bpp; ++j) { row[i * bpp + j] = (unsigned char)(p >> (8 * j)); }
            }
            if (uos_nfd_write(fd, row, count * bpp) != (int64_t)(count * bpp)) { return false; }
            x += count;
        }
    }
    return true;
}
struct document {
    const char *path;
    void *raw, *scratch;
    uint32_t *pixels;
    struct image_info image;
    size_t bytes, count;
    unsigned state, fd;
    bool text;
};
enum { DOC_FAILED, DOC_LOADING, DOC_IMAGE, DOC_DECODE, DOC_READY };

static bool prepare_document(struct document *doc)
{
    int64_t file = uos_nfd_open(doc->path, UOS_READ);
    if (file < 0) { return false; }
    doc->fd = (unsigned)file;
    struct uos_file_info info;
    bool ok = !uos_nfd_fstat(doc->fd, &info) && info.bytes <= 16 * 1024 * 1024;
    if (ok) {
        doc->bytes = (size_t)info.bytes;
        doc->raw = reserve(doc->bytes ? doc->bytes : 1);
        ok = doc->raw != NULL;
    }
    if (!ok) { (void)uos_nfd_close(doc->fd); }
    return ok;
}

static unsigned read_document(struct document *doc)
{
    bool ok = true;
    for (size_t at = 0; ok && at < doc->bytes;) {
        size_t chunk = doc->bytes - at < 512 ? doc->bytes - at : 512;
        int64_t received = uos_nfd_read(doc->fd, (unsigned char *)doc->raw + at, chunk);
        ok = received > 0 && (uint64_t)received <= chunk;
        if (ok) { at += (size_t)received; }
    }
    (void)uos_nfd_close(doc->fd);
    if (!ok) { return DOC_FAILED; }
    if (image_probe(doc->raw, doc->bytes, &doc->image)) { return DOC_IMAGE; }
    const unsigned char *raw = doc->raw;
    bool image_header = (doc->bytes >= 2 && ((raw[0] == 'B' && raw[1] == 'M') || raw[0] == 0x89));
    doc->text = !image_header && utf8_text(raw, doc->bytes);
    return doc->text ? DOC_READY : DOC_FAILED;
}

static bool prepare_image(struct document *doc)
{
    doc->count = (size_t)doc->image.width * doc->image.height;
    doc->pixels = reserve(doc->count * sizeof(*doc->pixels));
    doc->scratch = reserve(doc->image.scratch);
    return doc->pixels && (!doc->image.scratch || doc->scratch);
}

static bool decode_image(struct document *doc)
{ return image_decode(doc->raw, doc->bytes, doc->pixels, doc->count, doc->scratch, doc->image.scratch); }

static int load_worker(void *context)
{
    struct document *doc = context;
    unsigned state = read_document(doc);
    if (state == DOC_IMAGE) {
        /* The leader owns mmap. The worker handles disk reads and decoding. */
        __atomic_store_n(&doc->state, DOC_IMAGE, __ATOMIC_RELEASE);
        do {
            (void)uos_word_wait(&doc->state, DOC_IMAGE, 50);
            state = __atomic_load_n(&doc->state, __ATOMIC_ACQUIRE);
        } while (state == DOC_IMAGE);
        if (state == DOC_DECODE) { state = decode_image(doc) ? DOC_READY : DOC_FAILED; }
    }
    __atomic_store_n(&doc->state, state, __ATOMIC_RELEASE);
    return 0;
}

static size_t next_line(const struct document *doc, size_t at)
{
    const unsigned char *p = doc->raw;
    while (at < doc->bytes && p[at] != '\n') { ++at; }
    return at + (at < doc->bytes);
}

static void show_document(
    struct gui_client *window, const struct document *doc, unsigned zoom, unsigned x, unsigned y, size_t first)
{
    memset(window->pixels, 0, GUI_BYTES);
    if (doc->text) {
        const unsigned char *p = doc->raw;
        for (unsigned row = 0; row < GUI_HEIGHT; row += 8 * zoom) {
            size_t next = next_line(doc, first), end = next;
            while (end > first && (p[end - 1] == '\n' || p[end - 1] == '\r')) { --end; }
            size_t from = utf8_column(p, first, end, x);
            if (zoom == 1) {
                gui_text_span(window->pixels, 0, row, p + from, end - from, 0xffff);
            } else {
                char line[128];
                size_t to = utf8_column(p, from, end, 4), bytes = to - from;
                while (bytes >= sizeof(line)) {
                    to = utf8_previous(p, to);
                    bytes = to - from;
                }
                memcpy(line, p + from, bytes);
                line[bytes] = 0;
                gui_text_scaled(window->pixels, 0, row, line, 0xffff, zoom == 2 ? 16 : 32);
            }
            first = next;
        }
        return;
    }
    unsigned sw = doc->image.width, sh = doc->image.height;
    unsigned w = GUI_WIDTH, h = GUI_HEIGHT;
    if ((uint64_t)sw * h > (uint64_t)sh * w) {
        h = (sh * w + sw - 1) / sw;
    } else {
        w = (sw * h + sh - 1) / sh;
    }
    w *= zoom;
    h *= zoom;
    unsigned max_x = w > GUI_WIDTH ? w - GUI_WIDTH : 0, max_y = h > GUI_HEIGHT ? h - GUI_HEIGHT : 0;
    unsigned pan_x = x < max_x ? x : max_x, pan_y = y < max_y ? y : max_y;
    unsigned left = w < GUI_WIDTH ? (GUI_WIDTH - w) / 2 : 0, top = h < GUI_HEIGHT ? (GUI_HEIGHT - h) / 2 : 0;
    for (unsigned row = top; row < GUI_HEIGHT && row - top < h; ++row) {
        unsigned sy = (row - top + pan_y) * sh / h;
        for (unsigned col = left; col < GUI_WIDTH && col - left < w; ++col) {
            unsigned sx = (col - left + pan_x) * sw / w;
            window->pixels[row * GUI_WIDTH + col] = (uint16_t)to_pixel(doc->pixels[(size_t)sy * sw + sx], 0);
        }
    }
}

static void scroll_document(const struct document *doc, int steps, size_t *line, unsigned *y)
{
    if (!doc->text) {
        const int next = (int)*y - steps * 4;
        *y = next < 0 ? 0 : next > 4096 ? 4096 : (unsigned)next;
        return;
    }
    while (steps < 0) {
        *line = next_line(doc, *line);
        ++steps;
    }
    const unsigned char *text = doc->raw;
    while (steps > 0 && *line) {
        --*line;
        while (*line && text[*line - 1] != '\n') { --*line; }
        --steps;
    }
}

static int view_document(const char *path, bool check)
{
    struct gui_client window;
    if (!gui_open(&window, "Document Viewer")) {
        uos_puts("imgview: could not open a compositor window\n");
        return 1;
    }
    struct ui_rect full = {0, 0, GUI_WIDTH, GUI_HEIGHT};
    gui_text_scaled(window.pixels, 0, 8, "Loading", 0xffff, 8);
    bool ok = gui_present(&window, full), cancelled = false, joined = false;
    struct document doc = {.path = path, .state = DOC_LOADING};
    bool prepared = ok && prepare_document(&doc);
    int64_t worker = prepared ? uos_thread_create(load_worker, &doc, 0) : UOS_ERROR;
    if (worker <= 0) {
        if (prepared) { (void)uos_nfd_close(doc.fd); }
        doc.state = DOC_FAILED;
    }
    unsigned zoom = 1, x = 0, y = 0;
    size_t line = 0;
    int64_t until = check ? uos_time_ms() + 5000 : INT64_MAX;
    bool drawn = false;
    while (ok && uos_time_ms() < until) {
        unsigned state = __atomic_load_n(&doc.state, __ATOMIC_ACQUIRE);
        if (state == DOC_IMAGE) {
            state = prepare_image(&doc) ? DOC_DECODE : DOC_FAILED;
            __atomic_store_n(&doc.state, state, __ATOMIC_RELEASE);
            (void)uos_word_wake(&doc.state, 1);
        }
        if ((state == DOC_READY || state == DOC_FAILED) && !joined) {
            joined = true;
            if (worker > 0 && uos_thread_join((uint64_t)worker)) { state = doc.state = DOC_FAILED; }
        }
        if (joined && !drawn) {
            drawn = true;
            if (state == DOC_READY) {
                show_document(&window, &doc, zoom, x, y, line);
            } else {
                memset(window.pixels, 0, GUI_BYTES);
                gui_text_scaled(window.pixels, 0, 0, "Open failed", 0xffff, 8);
                gui_text_scaled(window.pixels, 0, 16, "Esc Close", 0x9dff, 8);
            }
            ok = gui_present(&window, full);
            if (ok && state == DOC_READY && check) {
                char sample[GUI_CLIPBOARD_BYTES] = "/boot/CONFIG.TXT";
                unsigned mime = CLIP_FILE_PATH;
                ok = gui_clipboard_typed(&window, sample, &mime, true);
                memset(sample, 0, sizeof(sample));
                mime = 0;
                ok = ok && gui_clipboard_typed(&window, sample, &mime, false) && mime == CLIP_FILE_PATH &&
                    !strcmp(sample, "/boot/CONFIG.TXT");
                memset(sample, 'x', sizeof(sample));
                ok = ok && !gui_clipboard(&window, sample, true);
                (void)strlcpy(sample, "ourgui-shared-clipboard", sizeof(sample));
                ok = ok && gui_clipboard(&window, sample, true);
                if (ok) { uos_puts("PASS: typed GUI clipboard round trip and bounded copy.\n"); }
                until = uos_time_ms() + 2800;
                if (!ok) { uos_puts("imgview: compositor clipboard check failed\n"); }
            }
            if (ok) {
                uos_puts(
                    state == DOC_READY ? (doc.text ? "imgview: text displayed\n" : "imgview: window displayed\n")
                                       : "imgview: malformed or unreadable document\n");
            }
            if (check && state == DOC_FAILED) { break; }
        }
        struct canvas_input event;
        if (!gui_next(&window, &event, 50)) { continue; }
        if (event.kind == CANVAS_KEY && (event.key == 'q' || event.key == 27 || event.key == CANVAS_CLOSE)) {
            cancelled = true;
            break;
        }
        if (state != DOC_READY) { continue; }
        if (event.kind == CANVAS_SCROLL) {
            if (event.key < -127 || event.key > 127 || !event.key) { continue; }
            scroll_document(&doc, event.key, &line, &y);
        } else {
            int key = event.key;
            if (event.kind == CANVAS_ZOOM && key) {
                key = key > 0 ? '+' : '-';
            } else if (event.kind != CANVAS_KEY) {
                continue;
            }
            switch (key) {
                case '+':
                case '=':
                    if (zoom < 4) { ++zoom; }
                    break;
                case '-':
                    if (zoom > 1) { --zoom; }
                    break;
                case UOS_KEY_LEFT: x = x > 4 ? x - 4 : 0; break;
                case UOS_KEY_RIGHT:
                    if (x < 4096) { x += 4; }
                    break;
                case UOS_KEY_DOWN: scroll_document(&doc, -1, &line, &y); break;
                case UOS_KEY_UP: scroll_document(&doc, 1, &line, &y); break;
                default: continue;
            }
        }
        show_document(&window, &doc, zoom, x, y, line);
        ok = gui_present(&window, full);
    }
    gui_close(&window);
    /* On cancellation the process owns worker and all outstanding mappings.
     * Exit tears them down together, even when the decoder is still running. */
    return ok && (cancelled || (joined && (!check || doc.state == DOC_READY))) ? 0 : 1;
}
/* Decode in user space and write the fixed raw format the kernel desktop
 * accepts for wallpapers and previews (include/image_raw.h). */
static bool write_raw(const char *output, const struct document *doc)
{
    if (doc->image.width > IMAGE_RAW_DIMENSION_MAX || doc->image.height > IMAGE_RAW_DIMENSION_MAX) { return false; }
    unsigned char block[512];
    image_raw_put_header(block, doc->image.width, doc->image.height);
    /* Create or truncate with the header, then append the pixel rows. */
    if (uos_replace(output, block, IMAGE_RAW_HEADER) != IMAGE_RAW_HEADER) { return false; }
    int64_t handle = uos_open(output, UOS_READ | UOS_WRITE);
    if (handle < 0) { return false; }
    bool ok = uos_seek((uint64_t)handle, IMAGE_RAW_HEADER, UOS_SEEK_SET) == IMAGE_RAW_HEADER;
    for (size_t at = 0; ok && at < doc->count;) {
        size_t n = doc->count - at < sizeof(block) / 4 ? doc->count - at : sizeof(block) / 4;
        for (size_t i = 0; i < n; ++i) {
            uint32_t p = doc->pixels[at + i];
            for (unsigned j = 0; j < 4; ++j) { block[4 * i + j] = (unsigned char)(p >> (8 * j)); }
        }
        ok = uos_write_file((uint64_t)handle, block, n * 4) == (int64_t)(n * 4);
        at += n;
    }
    return !uos_close((uint64_t)handle) && ok;
}
int app_main(void)
{
    char path[256], option[16];
    int64_t argc = uos_argc();
    if (argc == 4 && uos_arg(1, option, sizeof(option)) > 0 && text_equal(option, "-raw")) {
        char output[256];
        if (uos_arg(2, output, sizeof(output)) <= 0 || uos_arg(3, path, sizeof(path)) <= 0) { return 2; }
        struct document doc = {.path = path};
        bool ok = prepare_document(&doc) && read_document(&doc) == DOC_IMAGE && prepare_image(&doc) &&
            decode_image(&doc) && write_raw(output, &doc);
        uos_puts(ok ? "imgview: raw image written\n" : "imgview: image could not be converted\n");
        return ok ? 0 : 1;
    }
    if (argc == 2 && uos_arg(1, option, sizeof(option)) > 0 && text_equal(option, "--gui")) {
        struct gui_client window;
        if (!gui_open(&window, "Open Image")) { return 1; }
        bool chosen = gui_file_dialog(&window, false, path);
        gui_close(&window);
        if (!chosen) { return 0; }
        struct app_args args;
        char self[256];
        if (uos_arg(0, self, sizeof(self)) <= 0) { return 1; }
        args = (struct app_args){0};
        if (!dev_args_add(&args, self) || !dev_args_add(&args, "--gui") || !dev_args_add(&args, path)) { return 1; }
        return uos_exec(&args) < 0 ? 1 : 0;
    }
    bool has_option = argc == 3 && uos_arg(1, option, sizeof(option)) > 0;
    bool cover = has_option && text_equal(option, "-cover");
    bool check = has_option && text_equal(option, "--gui-check");
    bool gui = check || (has_option && text_equal(option, "--gui"));
    if ((!cover && !gui && argc != 2) || uos_arg(cover || gui ? 2 : 1, path, sizeof(path)) <= 0) {
        uos_puts("Usage: imgview [-cover | --gui] FILE | imgview -raw OUT FILE\n");
        return 2;
    }
    if (gui) { return view_document(path, check); }
    struct document doc = {.path = path};
    bool ok = prepare_document(&doc) && read_document(&doc) == DOC_IMAGE && prepare_image(&doc) && decode_image(&doc);
    if (ok) {
        int64_t fd = uos_nfd_open("/dev/fb0", UOS_WRITE);
        struct uos_fb_mode mode;
        ok = fd >= 0 && !uos_ioctl((unsigned)fd, UOS_IOCTL_FB_MODE, &mode, sizeof(mode)) &&
            paint((unsigned)fd, &mode, &doc.image, doc.pixels, cover);
        if (fd >= 0) { (void)uos_nfd_close((unsigned)fd); }
    }
    uos_puts(ok ? "imgview: image displayed\n" : "imgview: image or framebuffer unavailable\n");
    return ok ? 0 : 1;
}
