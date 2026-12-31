#include "gui_client.h"
#include "desktop_clipboard.h"
#include "user.h"
#include "libc.h"
#include "ui.h"

enum { COLUMNS = 80, ROWS = 24, VISIBLE = 19 };
struct pane {
    char path[256];
    unsigned row, top;
};
static const struct ui terminal;

static void position(int x, int y) { printf("\033[%d;%dH", y / 8 + 1, x + 1); }

static void display_text(int x, int y, const char *text)
{
    position(x, y);
    char safe[COLUMNS];
    size_t length = 0;
    for (; *text && length < sizeof(safe); ++text) {
        unsigned char byte = (unsigned char)*text;
        safe[length++] = byte >= 32 && byte < 127 ? (char)byte : '?';
    }
    uos_write(safe, length);
}

static const struct ui terminal = {.clip = {0, 0, COLUMNS, ROWS * 8}, .text = display_text};

static bool join(char out[256], const char *dir, const char *name, const char *suffix)
{
    int length = snprintf(out, 256, "%s%s%s%s", dir, dir[strlen(dir) - 1] == '/' ? "" : "/", name, suffix);
    return length > 0 && length < 256;
}

static void show(const struct pane *pane, int column, bool active)
{
    struct uos_entry entry;
    ui_label(&terminal, column, 0, pane->path, 39);
    for (unsigned row = 0; row < VISIBLE; ++row) {
        unsigned index = pane->top + row;
        int64_t result = uos_readdir(pane->path, index, &entry);
        if (result <= 0) { break; }
        if (active && index == pane->row) { uos_puts("\033[7m"); }
        char name[40];
        snprintf(name, sizeof(name), "%c %.35s", entry.type == UOS_DIRECTORY ? '/' : ' ', entry.name);
        ui_label(&terminal, column, 8 * (row + 1), name, 39);
        if (active && index == pane->row) { uos_puts("\033[0m"); }
    }
}

static void parent(struct pane *pane)
{
    char *last = strrchr(pane->path, '/');
    if (last == pane->path) {
        last[1] = 0;
    } else if (last) {
        *last = 0;
    }
    pane->row = pane->top = 0;
}

static bool directory(struct pane *pane, const char *path)
{
    struct uos_entry info;
    if (uos_stat(path, &info) < 0 || info.type != UOS_DIRECTORY) { return false; }
    (void)strlcpy(pane->path, path, sizeof(pane->path));
    size_t length = strlen(pane->path);
    while (length > 1 && pane->path[length - 1] == '/') { pane->path[--length] = 0; }
    pane->row = pane->top = 0;
    return true;
}

static int64_t key_read(void)
{
    int64_t key;
    do {
        key = uos_readkey(UOS_KEY_TIMEOUT_MAX_MS);
    } while (key == UOS_ETIMEDOUT);
    return key;
}

static bool raw_mode(void)
{
    for (unsigned i = 0; i < 25; ++i) {
        if (!uos_terminal_set_mode(0)) { return true; }
        if (uos_sleep_ms(10)) { break; }
    }
    return false;
}

static bool preview(const char *path)
{
    int64_t handle = uos_open(path, UOS_READ);
    if (handle < 0) { return false; }
    unsigned char bytes[256];
    int64_t length = uos_read((uint64_t)handle, bytes, sizeof(bytes));
    bool ok = uos_close((uint64_t)handle) == 0 && length >= 0;
    if (!ok) { return false; }
    uos_puts("\033[2J");
    ui_label(&terminal, 0, 0, path, COLUMNS);
    for (unsigned i = 0; i < (unsigned)length; i += 16) {
        position(0, (int)(i / 16 + 2) * 8);
        printf("%04x ", i);
        for (unsigned j = i; j < (unsigned)length && j < i + 16; ++j) { printf("%02x ", (unsigned)bytes[j]); }
    }
    ui_label(&terminal, 0, 22 * 8, "Hex preview (first 256 bytes). Press a key to return.", COLUMNS);
    return key_read() >= 0;
}

static bool argument(struct app_args *args, const char *value)
{
    size_t bytes = strlen(value) + 1;
    if (args->count == APP_ARG_LIMIT || bytes > APP_ARG_BYTES - args->used) { return false; }
    args->offset[args->count++] = args->used;
    memcpy(args->bytes + args->used, value, bytes);
    args->used += (unsigned)bytes;
    return true;
}

static int64_t launch(const char *program, const char *option, const char *path, const char *target, unsigned mode)
{
    struct app_args args = {0};
    struct uos_stdio io = {0};
    if (!argument(&args, program) || (option && (!argument(&args, option) || !argument(&args, path)))) { return -1; }
    if (target) { (void)strlcpy(io.output, target, sizeof(io.output)); }
    uos_puts("\033[0m\033[?25h\033[2J\033[H");
    if (uos_terminal_set_mode(mode)) { return UOS_EINTR; }
    int64_t pid = uos_spawn_ex(&args, target ? 30 : 60, target ? &io : NULL, 0);
    int64_t result = pid > 0 ? uos_wait((uint64_t)pid) : pid;
    if (!raw_mode()) { return UOS_EINTR; }
    if (!target && pid > 0) {
        position(0, 23 * 8);
        uos_puts("Press a key to return to the file manager.");
        if (key_read() < 0) { return UOS_EINTR; }
    }
    uos_puts("\033[?25l");
    return result;
}

struct transfer {
    char temporary[256], target[256];
    int64_t input, output;
    uint64_t copied, total;
    bool overwrite;
};

static void transfer_close(struct transfer *copy)
{
    if (copy->input >= 0) { (void)uos_close(copy->input); }
    if (copy->output >= 0) { (void)uos_close(copy->output); }
    if (*copy->temporary) { (void)uos_remove(copy->temporary, 0); }
    *copy = (struct transfer){.input = -1, .output = -1};
}

static bool transfer_start(struct transfer *copy, const char *source, const char *target, bool overwrite)
{
    struct uos_file_info info;
    copy->input = uos_open(source, UOS_READ);
    if (copy->input < 0 || uos_fstat(copy->input, &info)) { return false; }
    size_t prefix = (size_t)(strrchr(target, '/') - target) + 1;
    int length = snprintf(
        copy->temporary, sizeof(copy->temporary), "%.*s.ufm-%llu-%llu", (int)prefix, target,
        (unsigned long long)uos_getpid(), (unsigned long long)uos_time_ms());
    if (length < 0 || (size_t)length >= sizeof(copy->temporary)) {
        copy->temporary[0] = 0;
        return false;
    }
    copy->output = uos_open(copy->temporary, UOS_WRITE | UOS_CREATE | UOS_EXCL);
    if (copy->output < 0) {
        copy->temporary[0] = 0;
        return false;
    }
    (void)strlcpy(copy->target, target, sizeof(copy->target));
    copy->total = info.bytes;
    copy->overwrite = overwrite;
    return true;
}

/* Process one batch so Escape can cancel before the destination is published. */
static int transfer_step(struct transfer *copy)
{
    unsigned char buffer[512];
    for (unsigned i = 0; i < 8 && copy->copied < copy->total; ++i) {
        uint64_t remaining = copy->total - copy->copied;
        size_t size = remaining < sizeof(buffer) ? (size_t)remaining : sizeof(buffer);
        if (uos_read(copy->input, buffer, size) != (int64_t)size ||
            uos_write_file(copy->output, buffer, size) != (int64_t)size) {
            return -1;
        }
        copy->copied += size;
    }
    if (copy->copied < copy->total) { return 0; }
    int64_t closed = uos_close(copy->output);
    copy->output = -1;
    if (closed || uos_sync()) { return -1; }
    int64_t result =
        copy->overwrite ? uos_publish(copy->temporary, copy->target) : uos_rename(copy->temporary, copy->target);
    if (result) { return -1; }
    copy->temporary[0] = 0;
    return 1;
}

static int gui_browser(struct pane *pane, bool check)
{
    struct gui_client window;
    if (!gui_open(&window, "Files")) { return 1; }
    bool ok = true, shown = false;
    struct ui_widget rows[] = {
        {.kind = UI_WIDGET_BUTTON},
        {.kind = UI_WIDGET_BUTTON},
    };
    struct ui_scene list;
    ui_scene_init(&list, rows, 2);
    (void)ui_scene_layout(&list, (struct ui_rect){0, 16, GUI_WIDTH, 16}, 0, true);
    struct transfer transfer = {.input = -1, .output = -1};
    const char *status = "C copy M move R rename";
    int64_t viewer = 0;
    if (check) {
        char sample[GUI_CLIPBOARD_BYTES];
        ok = gui_clipboard(&window, sample, false) && !strcmp(sample, "ourgui-shared-clipboard");
    }
    int64_t end = check ? uos_time_ms() + 2800 : INT64_MAX;
    while (ok && uos_time_ms() < end) {
        memset(window.pixels, 0, GUI_BYTES);
        gui_text_scaled(window.pixels, 0, 0, pane->path, 0x07ff, 8);
        char progress[40];
        if (transfer.output >= 0) {
            snprintf(
                progress, sizeof(progress), "%u%% Esc stops",
                transfer.total ? (unsigned)(transfer.copied * 100 / transfer.total) : 100);
        }
        gui_text_scaled(window.pixels, 0, 8, transfer.output >= 0 ? progress : status, 0xffe0, 8);
        for (unsigned row = 0; row < 2; ++row) {
            struct uos_entry entry;
            unsigned index = pane->top + row;
            if (uos_readdir(pane->path, index, &entry) <= 0) { break; }
            unsigned y = (unsigned)rows[row].bounds.y;
            if (index == pane->row) {
                for (unsigned i = y * GUI_WIDTH; i < (y + 8) * GUI_WIDTH; ++i) { window.pixels[i] = 0x21ab; }
            }
            char label[9];
            snprintf(label, sizeof(label), "%c%.7s", entry.type == UOS_DIRECTORY ? '/' : ' ', entry.name);
            gui_text(window.pixels, 0, y, label, 0xffff);
        }
        ok = gui_present(&window, (struct ui_rect){0, 0, GUI_WIDTH, GUI_HEIGHT});
        if (!ok) { break; }
        if (!shown) {
            uos_puts("ufm: window displayed\n");
            shown = true;
        }
        struct canvas_input event;
        if (transfer.output >= 0) {
            bool pending = gui_next(&window, &event, 1);
            if (pending && event.kind == CANVAS_KEY && (event.key == 27 || event.key == CANVAS_CLOSE)) {
                transfer_close(&transfer);
                status = "Copy cancelled";
                if (event.key == CANVAS_CLOSE) { break; }
                continue;
            }
            int result = transfer_step(&transfer);
            if (result) {
                transfer_close(&transfer);
                status = result > 0 ? "Copy complete" : "Copy failed";
                uos_puts(result > 0 ? "ufm: copy complete\n" : "ufm: copy failed\n");
            }
            continue;
        }
        while (!gui_next(&window, &event, 200) && uos_time_ms() < end) {
            struct uos_child_info info;
            if (viewer && !uos_child_poll((uint64_t)viewer, &info) && info.finished) {
                (void)uos_wait((uint64_t)viewer);
                viewer = 0;
            }
        }
        if (uos_time_ms() >= end) { break; }
        struct uos_entry entry;
        if (event.kind == CANVAS_POINTER) {
            unsigned row = ui_scene_pointer(&list, event.x, event.y, (event.buttons & 1) != 0);
            if (row < list.count) {
                unsigned selected = pane->top + row;
                if (uos_readdir(pane->path, selected, &entry) > 0) { pane->row = selected; }
            }
            continue;
        }
        if (event.kind != CANVAS_KEY) { continue; }
        if (event.key == 'q' || event.key == CANVAS_CLOSE) { break; }
        if (event.key == '\t' || event.key == CANVAS_BACKTAB) {
            list.focus = pane->row - pane->top;
            if (ui_scene_key(&list, event.key == CANVAS_BACKTAB ? UI_BACKTAB : '\t')) {
                unsigned selected = pane->top + list.focus;
                if (uos_readdir(pane->path, selected, &entry) > 0) { pane->row = selected; }
            }
            continue;
        }
        if (event.key == 'C' || event.key == 'm' || event.key == 'r') {
            char source[256], target[256];
            if (uos_readdir(pane->path, pane->row, &entry) <= 0 || entry.type != UOS_FILE ||
                !join(source, pane->path, entry.name, "")) {
                status = "Select a file";
                continue;
            }
            (void)strlcpy(target, source, sizeof(target));
            if (!gui_file_dialog(&window, true, target) || !strcmp(source, target)) {
                status = "Cancelled";
                continue;
            }
            struct uos_file_metadata existing;
            int64_t present = uos_vfs_control(UOS_VFS_LSTAT, target, (uintptr_t)&existing, sizeof(existing));
            bool replace = !present;
            if (replace) {
                memset(window.pixels, 0, GUI_BYTES);
                gui_text_scaled(window.pixels, 0, 0, "Target exists", 0xffff, 8);
                gui_text_scaled(window.pixels, 0, 16, "R Replace", 0xffe0, 8);
                gui_text_scaled(window.pixels, 0, 24, "Esc Keep", 0xffff, 8);
                if (!gui_present(&window, (struct ui_rect){0, 0, GUI_WIDTH, GUI_HEIGHT})) { break; }
                struct canvas_input choice;
                do {
                } while (!gui_next(&window, &choice, 200) || (choice.kind != CANVAS_KEY && !(choice.buttons & 1)));
                if ((choice.kind == CANVAS_KEY && choice.key != 'r') ||
                    (choice.kind == CANVAS_POINTER && (choice.y < 16 || choice.y >= 24))) {
                    status = "Kept destination";
                    continue;
                }
            } else if (present != UOS_ENOENT) {
                status = "Invalid target";
                continue;
            }
            if (event.key == 'C') {
                if (!transfer_start(&transfer, source, target, replace)) {
                    transfer_close(&transfer);
                    status = "Copy failed";
                    uos_puts("ufm: copy failed\n");
                }
            } else {
                int64_t moved = replace ? uos_publish(source, target) : uos_rename(source, target);
                status = moved ? "Move failed" : event.key == 'r' ? "Renamed" : "Moved";
                if (!moved) { pane->row = pane->top = 0; }
            }
            continue;
        }
        if (event.key == UOS_KEY_LEFT) {
            parent(pane);
            continue;
        }
        if ((event.key == 'k' || event.key == UOS_KEY_UP) && pane->row) { --pane->row; }
        if ((event.key == 'j' || event.key == UOS_KEY_DOWN) && uos_readdir(pane->path, pane->row + 1, &entry) > 0) {
            ++pane->row;
        }
        if (pane->row < pane->top) { pane->top = pane->row; }
        if (pane->row >= pane->top + 2) { pane->top = pane->row - 1; }
        list.focus = pane->row - pane->top;
        if (event.key == 'c' || event.key == CANVAS_COPY || ui_scene_activate(&list, event.key) < list.count ||
            event.key == UOS_KEY_RIGHT || event.key == CANVAS_PASTE) {
            char target[256];
            if (event.key == CANVAS_PASTE) {
                char text[GUI_CLIPBOARD_BYTES];
                unsigned mime = 0;
                if (!gui_clipboard_typed(&window, text, &mime, false) || mime != CLIP_FILE_PATH ||
                    strlen(text) >= sizeof(target) || uos_stat(text, &entry)) {
                    status = "Path unavailable";
                    continue;
                }
                (void)strlcpy(target, text, sizeof(target));
            } else if (uos_readdir(pane->path, pane->row, &entry) <= 0 || !join(target, pane->path, entry.name, "")) {
                continue;
            }
            if (event.key == 'c' || event.key == CANVAS_COPY) {
                char text[GUI_CLIPBOARD_BYTES];
                if (strlen(target) >= sizeof(text)) {
                    status = "Path too long";
                    continue;
                }
                (void)strlcpy(text, target, sizeof(text));
                unsigned mime = CLIP_FILE_PATH;
                status = gui_clipboard_typed(&window, text, &mime, true) ? "Path copied" : "Clipboard unavailable";
            } else if (entry.type == UOS_DIRECTORY) {
                (void)directory(pane, target);
            } else if (!viewer) {
                struct app_args args = {0};
                if (argument(&args, "/boot/IMGVIEW.ELF") && argument(&args, "--gui") && argument(&args, target)) {
                    int64_t pid = uos_spawn_ex(&args, 60, NULL, 0);
                    if (pid > 0) {
                        viewer = pid;
                    } else {
                        status = "Viewer unavailable";
                    }
                }
            }
        }
    }
    transfer_close(&transfer);
    gui_close(&window);
    return ok ? 0 : 1;
}
int app_main(void)
{
    struct pane panes[2] = {0};
    char cwd[256], other[256] = "/tmp";
    int64_t argc = uos_argc();
    char option[16];
    if (argc >= 2 && uos_arg(1, option, sizeof(option)) > 0 &&
        (!strcmp(option, "--gui") || !strcmp(option, "--gui-check"))) {
        if (argc > 3 || uos_getcwd(cwd, sizeof(cwd)) < 0 || (argc == 3 && uos_arg(2, cwd, sizeof(cwd)) <= 0) ||
            !directory(&panes[0], cwd)) {
            return 2;
        }
        return gui_browser(&panes[0], !strcmp(option, "--gui-check"));
    }
    if (argc > 3 || uos_getcwd(cwd, sizeof(cwd)) < 0 || (argc >= 2 && uos_arg(1, cwd, sizeof(cwd)) <= 0) ||
        (argc == 3 && uos_arg(2, other, sizeof(other)) <= 0) || *cwd != '/' || *other != '/' ||
        !directory(&panes[0], cwd) || !directory(&panes[1], other)) {
        uos_puts("Usage: ufm [/left-directory [/right-directory]]\n");
        return 2;
    }
    int64_t mode = uos_terminal_mode();
    if (mode < 0 || !raw_mode()) {
        uos_puts("ufm: interactive terminal required\n");
        return 1;
    }
    unsigned active = 0;
    const char *status = "";
    int result = 0;
    uos_puts("\033[?25l");
    for (;;) {
        uos_puts("\033[2J");
        show(&panes[0], 0, active == 0);
        show(&panes[1], 41, active == 1);
        ui_label(&terminal, 0, 21 * 8, status, COLUMNS);
        ui_label(&terminal, 0, 22 * 8, "Arrows browse  Tab pane  Enter open  c copy  m move  r clone", COLUMNS);
        ui_label(&terminal, 0, 23 * 8, "a tar.gz directory  z gzip file  h hex preview  q quit", COLUMNS);
        int64_t key = key_read();
        if (key == 'q' || key == 3 || key < 0) {
            result = key < 0 ? 1 : key == 3 ? 130 : 0;
            break;
        }
        status = "";
        if (key == '\t') {
            active ^= 1;
            continue;
        }
        struct pane *pane = &panes[active];
        struct uos_entry entry;
        if (key == UOS_KEY_LEFT) {
            parent(pane);
            continue;
        }
        if (key == UOS_KEY_UP) {
            if (pane->row) { --pane->row; }
            if (pane->row < pane->top) { pane->top = pane->row; }
            continue;
        }
        if (key == UOS_KEY_DOWN) {
            if (uos_readdir(pane->path, pane->row + 1, &entry) > 0) { ++pane->row; }
            if (pane->row >= pane->top + VISIBLE) { pane->top = pane->row - VISIBLE + 1; }
            continue;
        }
        if (uos_readdir(pane->path, pane->row, &entry) <= 0) { continue; }
        char path[256], target[256];
        if (!join(path, pane->path, entry.name, "")) {
            status = "Path too long";
            continue;
        }
        if (key == '\n' || key == '\r' || key == UOS_KEY_RIGHT) {
            if (entry.type == UOS_DIRECTORY) {
                (void)directory(pane, path);
                continue;
            }
            size_t length = strlen(path);
            if (length < 4 || (strcmp(path + length - 4, ".elf") && strcmp(path + length - 4, ".ELF"))) {
                status = "Select an ELF to launch or use h for hex preview";
                continue;
            }
            int64_t child = launch(path, NULL, NULL, NULL, (unsigned)mode);
            if (child == UOS_EINTR) {
                result = 1;
                break;
            }
            status = child == 0 ? "Program exited successfully" : "Program failed";
            continue;
        }
        if (key == 'h') {
            status = preview(path) ? "" : "Preview failed";
            continue;
        }
        if (key != 'a' && key != 'z' && key != 'r' && key != 'm' && key != 'c') { continue; }
        if ((key == 'a') != (entry.type == UOS_DIRECTORY) && key != 'm') {
            status = "Operation does not apply to this entry";
            continue;
        }
        const char *suffix = key == 'a' ? ".tar.gz" : key == 'z' ? ".gz" : "";
        if (!join(target, panes[active ^ 1].path, entry.name, suffix)) {
            status = "Destination path too long";
            continue;
        }
        struct uos_file_metadata metadata;
        if (uos_vfs_control(UOS_VFS_LSTAT, target, (uintptr_t)&metadata, sizeof(metadata)) != UOS_ENOENT) {
            status = "Destination exists or cannot be checked";
            continue;
        }
        int64_t action = key == 'c' ? uos_copy(path, target)
            : key == 'm'            ? uos_rename(path, target)
            : key == 'r'            ? uos_reflink(path, target)
            : key == 'a'            ? launch("/boot/TAR.ELF", "create-gz", path, target, (unsigned)mode)
                                    : launch("/boot/COMPRESS.ELF", "gzip", path, target, (unsigned)mode);
        if (action == UOS_EINTR && (key == 'a' || key == 'z')) {
            result = 1;
            break;
        }
        status = action >= 0 && ((key != 'a' && key != 'z') || !action) ? "Operation complete" : "Operation failed";
        if (!action && key == 'm') { pane->row = pane->top = 0; }
    }
    uos_puts("\033[0m\033[?25h\033[2J\033[H");
    return uos_terminal_set_mode((unsigned)mode) ? 1 : result;
}
