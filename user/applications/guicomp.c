#include "gui_client.h"
#include "libc.h"
#include "desktop_clipboard.h"
#include "../../drivers/display/font8x8.h"

enum {
    TITLE = 10,
    TASKBAR = 16,
    WORK_HEIGHT = CANVAS_HEIGHT - TASKBAR,
    LAUNCH_WIDTH = 40,
    WORKSPACES = 4,
    TAB_WIDTH = (CANVAS_WIDTH - LAUNCH_WIDTH) / GUI_WINDOWS
};
struct window {
    char peer[UOS_LOCAL_NAME_MAX + 1], title[24];
    const uint16_t *pixels;
    struct ui_rect rect;
    uint64_t order;
    int64_t activity;
    unsigned desktop;
    bool live, minimized;
    int workspace_slot;
};
struct workspace_entry {
    struct ui_rect rect;
    char command[256];
    int64_t pid;
    uint64_t order;
    unsigned desktop;
    bool minimized, enrolled, transient;
};
static struct {
    char path[256];
    struct workspace_entry entries[GUI_WINDOWS];
    unsigned count;
} workspace;
static const struct {
    const char *name, *command;
} applications[] = {
    {"Files", "/boot/UFM.ELF --gui /data"},       {"Editor", "/boot/EDIT.ELF --gui"}, {"Terminal", "/boot/UTERM.ELF"},
    {"Open document", "/boot/IMGVIEW.ELF --gui"}, {"Software", "/boot/SOFTWARE.ELF"},
};
enum { APPLICATIONS = sizeof(applications) / sizeof(applications[0]), LAUNCH_ROW = 14, INSTALLED_LIMIT = 4 };
static struct {
    char name[32], path[128], extension[16];
} installed[INSTALLED_LIMIT];
static unsigned installed_count;
static struct ui_rect menu;
static struct {
    struct window windows[GUI_WINDOWS];
    struct ui_damage damage;
    uint64_t pixels_drawn, pixels_requested, frames, render_ms, peak_ms;
    uint64_t drag_first_frame;
    int64_t next_frame, drag_started;
    uint32_t pixels[CANVAS_WIDTH * CANVAS_HEIGHT];
    uint64_t sequence;
    int focus, drag, capture, x, y;
    unsigned buttons, opened, closed, peak, workspace;
    bool resize, launcher, saving, open_file;
    unsigned launcher_row;
    char file[128];
    unsigned file_bytes;
    char notice[32];
    char clipboard[GUI_CLIPBOARD_BYTES];
    unsigned clipboard_mime;
} desktop;
static const struct ui_rect screen = {0, 0, CANVAS_WIDTH, CANVAS_HEIGHT};
static const struct ui_rect taskbar = {0, WORK_HEIGHT, CANVAS_WIDTH, TASKBAR};
static const struct ui_rect notice_area = {0, 0, CANVAS_WIDTH, 16};

static int clamp(int n, int min, int max) { return n < min ? min : n > max ? max : n; }
static unsigned count_windows(void);
static unsigned launch_rows(void) { return APPLICATIONS + installed_count + 1; }

static void refresh_launcher(void)
{
    char table[768] = {0};
    int64_t fd = uos_open("/proc/desktop-apps", UOS_READ);
    size_t at = 0;
    if (fd >= 0) {
        while (at < sizeof(table) - 1) {
            size_t available = sizeof(table) - 1 - at;
            int64_t n = uos_read((uint64_t)fd, table + at, available > 512 ? 512 : available);
            if (n <= 0) { break; }
            at += (size_t)n;
        }
        (void)uos_close((uint64_t)fd);
    }
    installed_count = 0;
    for (char *line = table; *line && installed_count < INSTALLED_LIMIT;) {
        char *end = strchr(line, '\n');
        if (!end) { break; }
        *end = 0;
        char *path = strchr(line, ' ');
        char *ext = path ? strchr(path + 1, ' ') : NULL;
        if (path && ext) {
            *path++ = 0;
            *ext++ = 0;
            unsigned i = installed_count;
            if (strlen(line) < sizeof(installed[i].name) && strlen(path) < sizeof(installed[i].path) &&
                strlen(ext) < sizeof(installed[i].extension)) {
                (void)strlcpy(installed[i].name, line, sizeof(installed[i].name));
                (void)strlcpy(installed[i].path, path, sizeof(installed[i].path));
                (void)strlcpy(installed[i].extension, ext, sizeof(installed[i].extension));
                ++installed_count;
            }
        }
        line = end + 1;
    }
    int height = (int)launch_rows() * LAUNCH_ROW;
    menu = (struct ui_rect){CANVAS_WIDTH - 124, WORK_HEIGHT - height, 124, height};
    if (desktop.launcher_row >= launch_rows()) { desktop.launcher_row = 0; }
}

static bool workspace_row(char *line, bool has_desktop)
{
    if (workspace.count == GUI_WINDOWS) { return false; }
    unsigned value[6] = {0};
    for (unsigned i = 0; i < (has_desktop ? 6u : 5u); ++i) {
        char *space = strchr(line, ' ');
        if (!space) { return false; }
        *space = 0;
        if (!app_args_uint(line, 256, &value[i])) { return false; }
        line = space + 1;
    }
    struct app_args args;
    if (value[2] < 48 || value[3] < 32 || value[0] + value[2] > CANVAS_WIDTH || value[1] + value[3] > WORK_HEIGHT ||
        value[4] > 1 || value[5] >= WORKSPACES || *line != '/' ||
        strlen(line) >= sizeof(workspace.entries[0].command) || !app_args_parse(line, &args)) {
        return false;
    }
    struct workspace_entry *entry = &workspace.entries[workspace.count++];
    entry->order = ++desktop.sequence;
    entry->rect = (struct ui_rect){value[0], value[1], value[2], value[3]};
    entry->minimized = value[4] != 0;
    entry->desktop = value[5];
    (void)strlcpy(entry->command, line, sizeof(entry->command));
    return true;
}

static void workspace_load(void)
{
    char data[1536];
    int64_t fd = uos_open(workspace.path, UOS_READ);
    if (fd == UOS_ENOENT) { return; }
    if (fd < 0) {
        (void)strlcpy(desktop.notice, "Workspace unavailable", sizeof(desktop.notice));
        return;
    }
    struct uos_file_info info;
    bool ok = !uos_fstat(fd, &info) && info.bytes > 0 && info.bytes < sizeof(data);
    for (size_t at = 0; ok && at < info.bytes;) {
        unsigned count = info.bytes - at > 512 ? 512 : (unsigned)(info.bytes - at);
        ok = uos_read(fd, data + at, count) == count;
        at += count;
    }
    (void)uos_close(fd);
    if (ok) {
        data[info.bytes] = 0;
        char *line = data;
        bool has_desktop = !strncmp(data, "OurGUI 2\n", 9);
        ok = strlen(data) == info.bytes && (has_desktop || !strncmp(data, "OurGUI 1\n", 9));
        line += 9;
        while (ok && *line) {
            char *end = strchr(line, '\n');
            if (!end) {
                ok = false;
                break;
            }
            *end = 0;
            ok = workspace_row(line, has_desktop);
            line = end + 1;
        }
    }
    if (!ok) {
        workspace.count = 0;
        (void)strlcpy(desktop.notice, "Invalid workspace", sizeof(desktop.notice));
    }
}

static void workspace_start(void)
{
    for (unsigned i = 0; i < workspace.count; ++i) {
        struct workspace_entry *entry = &workspace.entries[i];
        struct app_args args;
        if (!app_args_parse(entry->command, &args)) { continue; }
        entry->pid = uos_spawn_ex(&args, 240, NULL, 0);
        if (entry->pid <= 0) {
            uos_puts("guicomp: cannot start ");
            uos_puts(args.bytes);
            uos_puts("\n");
            snprintf(desktop.notice, sizeof(desktop.notice), "Missing %.21s", args.bytes);
        }
    }
}

static void workspace_save(bool live_only)
{
    if (!*workspace.path || (!live_only && !workspace.count)) { return; }
    bool live[GUI_WINDOWS] = {0};
    for (unsigned i = 0; i < GUI_WINDOWS; ++i) {
        const struct window *win = &desktop.windows[i];
        if (!win->live || win->workspace_slot < 0) { continue; }
        struct workspace_entry *entry = &workspace.entries[win->workspace_slot];
        live[win->workspace_slot] = true;
        entry->rect = win->rect;
        entry->minimized = win->minimized;
        entry->order = win->order;
        entry->desktop = win->desktop;
    }
    char data[1536] = "OurGUI 2\n";
    size_t used = 9;
    bool written[GUI_WINDOWS] = {0};
    for (unsigned i = 0; i < workspace.count; ++i) {
        unsigned first = GUI_WINDOWS;
        for (unsigned j = 0; j < workspace.count; ++j) {
            if (!written[j] && (first == GUI_WINDOWS || workspace.entries[j].order < workspace.entries[first].order)) {
                first = j;
            }
        }
        written[first] = true;
        const struct workspace_entry *entry = &workspace.entries[first];
        if (entry->transient || ((live_only || entry->enrolled) && !live[first])) { continue; }
        int n = snprintf(
            data + used, sizeof(data) - used, "%d %d %d %d %u %u %s\n", entry->rect.x, entry->rect.y, entry->rect.w,
            entry->rect.h, entry->minimized, entry->desktop, entry->command);
        if (n < 0 || (size_t)n >= sizeof(data) - used) { return; }
        used += (size_t)n;
    }
    desktop.saving = uos_replace(workspace.path, data, used) == (int64_t)used && !uos_sync();
}

static void launch_command(const char *command, const char *name, const char *file)
{
    unsigned slot = 0;
    while (slot < workspace.count && workspace.entries[slot].pid > 0) { ++slot; }
    if (slot == GUI_WINDOWS || count_windows() == GUI_WINDOWS) {
        (void)strlcpy(desktop.notice, "Close a window first", sizeof(desktop.notice));
        return;
    }
    struct app_args args;
    if (!app_args_parse(command, &args)) { return; }
    if (file) {
        size_t bytes = strlen(file) + 1;
        if (args.count == APP_ARG_LIMIT || bytes > sizeof(args.bytes) - args.used) { return; }
        args.offset[args.count++] = args.used;
        memcpy(args.bytes + args.used, file, bytes);
        args.used += (unsigned)bytes;
    }
    int64_t pid = uos_spawn_ex(&args, 240, NULL, 0);
    if (pid <= 0) {
        snprintf(desktop.notice, sizeof(desktop.notice), "Missing %.18s", name);
        return;
    }
    if (slot == workspace.count) { ++workspace.count; }
    workspace.entries[slot] = (struct workspace_entry){
        .rect = {10 + (int)slot * 34, 10 + (int)slot * 24, 118, 74},
        .pid = pid,
        .order = ++desktop.sequence,
        .desktop = desktop.workspace,
        .enrolled = true,
        .transient = file != NULL};
    (void)strlcpy(workspace.entries[slot].command, command, sizeof(workspace.entries[slot].command));
}
static void launcher_select(void)
{
    desktop.launcher = false;
    unsigned row = desktop.launcher_row;
    if (row == launch_rows() - 1) {
        desktop.saving = false;
        workspace_save(true);
        (void)strlcpy(
            desktop.notice, desktop.saving ? "Workspace saved" : "Workspace save failed", sizeof(desktop.notice));
    } else if (row < APPLICATIONS) {
        launch_command(applications[row].command, applications[row].name, NULL);
    } else {
        launch_command(installed[row - APPLICATIONS].path, installed[row - APPLICATIONS].name, NULL);
    }
}
static void open_association(void)
{
    desktop.open_file = false;
    const char *extension = NULL;
    struct uos_entry entry;
    if (desktop.file[0] != '/') {
        (void)strlcpy(desktop.notice, "Enter an absolute path", sizeof(desktop.notice));
        return;
    }
    for (const char *p = desktop.file; *p; ++p) {
        if (*p == '/') {
            extension = NULL;
        } else if (*p == '.') {
            extension = p;
        }
    }
    if (extension && !uos_stat(desktop.file, &entry) && entry.type == UOS_FILE) {
        refresh_launcher();
        for (unsigned i = 0; i < installed_count; ++i) {
            if (!strcmp(extension, installed[i].extension)) {
                launch_command(installed[i].path, installed[i].name, desktop.file);
                return;
            }
        }
    }
    if (!uos_stat(desktop.file, &entry) && entry.type == UOS_FILE) {
        launch_command("/boot/IMGVIEW.ELF --gui", "Viewer", desktop.file);
        return;
    }
    (void)strlcpy(desktop.notice, "File unavailable", sizeof(desktop.notice));
}
static void reply(unsigned socket, const char *peer, struct gui_message *body)
{
    struct uos_local_message msg = {.data = (uintptr_t)body, .bytes = sizeof(*body), .fd = -1};
    memcpy(msg.name, peer, strlen(peer) + 1);
    (void)uos_sendmsg(socket, &msg);
}
static int find(const char *peer)
{
    for (unsigned i = 0; i < GUI_WINDOWS; ++i) {
        if (desktop.windows[i].live && !strcmp(peer, desktop.windows[i].peer)) { return (int)i; }
    }
    return -1;
}
static unsigned count_windows(void)
{
    unsigned count = 0;
    for (unsigned i = 0; i < GUI_WINDOWS; ++i) { count += desktop.windows[i].live; }
    return count;
}
static bool in_workspace(const struct window *win) { return win->live && win->desktop == desktop.workspace; }
static int top(void)
{
    int position = -1;
    for (unsigned i = 0; i < GUI_WINDOWS; ++i) {
        if (in_workspace(&desktop.windows[i]) && !desktop.windows[i].minimized &&
            (position < 0 || desktop.windows[i].order > desktop.windows[position].order)) {
            position = (int)i;
        }
    }
    return position;
}
static bool glyph(const char *text, int x, int y)
{
    if (x < 0 || y < 0 || y >= 8 || (size_t)x / 8 >= strlen(text)) { return false; }
    unsigned ch = (unsigned char)text[x / 8];
    return ch >= 32 && ch <= 126 && (font[ch - 32][y] & (1u << (x % 8)));
}

static bool paint_region(int canvas, struct ui_rect damage)
{
    struct ui_rect clip = ui_intersect(screen, damage);
    if (clip.w <= 0 || clip.h <= 0) { return true; }
    char launcher_label[] = "1 App";
    launcher_label[0] = (char)('1' + desktop.workspace);
    for (int y = clip.y; y < clip.y + clip.h; ++y) {
        for (int x = clip.x; x < clip.x + clip.w; ++x) {
            const struct window *front = NULL;
            for (unsigned i = 0; i < GUI_WINDOWS; ++i) {
                const struct window *win = &desktop.windows[i];
                if (in_workspace(win) && !win->minimized && ui_contains(win->rect, x, y) &&
                    (!front || win->order > front->order)) {
                    front = win;
                }
            }
            uint32_t pixel = 0xff14202c;
            if (front) {
                int lx = x - front->rect.x, ly = y - front->rect.y;
                if (ly < TITLE) {
                    pixel = desktop.focus >= 0 && front == &desktop.windows[desktop.focus] ? 0xff28569a : 0xff243044;
                    if (lx >= front->rect.w - 20 && lx < front->rect.w - 1 && ly >= 1 && ly <= 8) {
                        bool close = lx >= front->rect.w - 10;
                        unsigned column = (unsigned)(lx - front->rect.w + 20) % 10;
                        unsigned row = (unsigned)ly - 1;
                        pixel = close ? 0xff973743 : 0xff426889;
                        if (font[(close ? 'x' : '-') - 32][row] & (1u << column)) { pixel = 0xffffffff; }
                    } else if (lx >= 3 && ly >= 1 && ly <= 8 && (size_t)(lx - 3) / 8 < strlen(front->title)) {
                        unsigned ch = (unsigned char)front->title[(lx - 3) / 8];
                        if (ch >= 32 && ch <= 126 && (font[ch - 32][ly - 1] & (1u << ((lx - 3) % 8)))) {
                            pixel = 0xffffffff;
                        }
                    }
                } else if (lx == 0 || lx == front->rect.w - 1 || ly == front->rect.h - 1) {
                    pixel = 0xff7090a0;
                } else {
                    unsigned u = (unsigned)((lx - 1) * GUI_WIDTH / (front->rect.w - 2));
                    unsigned v = (unsigned)((ly - TITLE) * GUI_HEIGHT / (front->rect.h - TITLE - 1));
                    uint16_t sample = front->pixels[v * GUI_WIDTH + u];
                    pixel = 0xff000000u | ((uint32_t)(sample & 0xf800) << 8) | ((uint32_t)(sample & 0x7e0) << 5) |
                        ((sample & 31u) << 3);
                }
            }
            if (y >= WORK_HEIGHT) {
                unsigned slot = (unsigned)x / TAB_WIDTH, column = (unsigned)x % TAB_WIDTH;
                if (slot >= GUI_WINDOWS) { slot = GUI_WINDOWS - 1; }
                const struct window *tab = &desktop.windows[slot];
                pixel = in_workspace(tab) && column < TAB_WIDTH - 2
                    ? (tab->minimized                        ? 0xff354557
                           : slot == (unsigned)desktop.focus ? 0xff28569a
                                                             : 0xff243044)
                    : 0xff101923;
                if (in_workspace(tab) && column >= 3 && column < TAB_WIDTH - 3 && y >= WORK_HEIGHT + 4 &&
                    y < WORK_HEIGHT + 12) {
                    unsigned index = (column - 3) / 8, ch = (unsigned char)tab->title[index];
                    if (index < strlen(tab->title) && ch >= 32 && ch <= 126 &&
                        (font[ch - 32][y - WORK_HEIGHT - 4] & (1u << ((column - 3) % 8)))) {
                        pixel = 0xffffffff;
                    }
                }
                if (x >= CANVAS_WIDTH - LAUNCH_WIDTH) {
                    pixel = glyph(launcher_label, x - (CANVAS_WIDTH - LAUNCH_WIDTH), y - WORK_HEIGHT - 4) ? 0xffffffff
                        : desktop.launcher                                                                ? 0xff28569a
                                                                                                          : 0xff354557;
                }
            }
            if (desktop.launcher && ui_contains(menu, x, y)) {
                unsigned row = (unsigned)(y - menu.y) / LAUNCH_ROW;
                const char *label = row == launch_rows() - 1 ? "Save workspace"
                    : row < APPLICATIONS                     ? applications[row].name
                                                             : installed[row - APPLICATIONS].name;
                pixel = glyph(label, x - menu.x - 5, (y - menu.y) % LAUNCH_ROW - 3) ? 0xffffffff
                    : row == desktop.launcher_row                                   ? 0xff28569a
                                                                                    : 0xff243044;
            }
            if (desktop.open_file && y < 32) {
                const char *line = y < 16 ? "Open file: enter absolute path"
                                          : desktop.file + (desktop.file_bytes > 30 ? desktop.file_bytes - 30 : 0);
                pixel = glyph(line, x - 4, y % 16 - 4) ? 0xffffffff : 0xff28569a;
            } else if (*desktop.notice && y < notice_area.h) {
                pixel = glyph(desktop.notice, x - 4, y - 4) || glyph("x", x - CANVAS_WIDTH + 12, y - 4) ? 0xffffffff
                                                                                                        : 0xff694626;
            }
            desktop.pixels[(unsigned)y * CANVAS_WIDTH + (unsigned)x] = pixel;
        }
    }
    if (canvas < 0) { return true; }
    if (uos_nfd_seek((unsigned)canvas, 0, UOS_SEEK_SET)) { return false; }
    if (clip.w != CANVAS_WIDTH || clip.h != CANVAS_HEIGHT) {
        struct canvas_region region = {(unsigned)clip.x, (unsigned)clip.y, (unsigned)clip.w, (unsigned)clip.h};
        if (uos_ioctl((unsigned)canvas, UOS_IOCTL_CANVAS_REGION, &region, sizeof(region))) { return false; }
    }
    for (int y = clip.y; y < clip.y + clip.h; ++y) {
        const unsigned char *row = (const unsigned char *)(desktop.pixels + y * CANVAS_WIDTH + clip.x);
        unsigned bytes = (unsigned)clip.w * sizeof(uint32_t);
        for (unsigned offset = 0; offset < bytes; offset += 512) {
            unsigned length = bytes - offset > 512 ? 512 : bytes - offset;
            if (uos_nfd_write((unsigned)canvas, row + offset, length) != length) { return false; }
        }
    }
    return !uos_ioctl((unsigned)canvas, UOS_IOCTL_CANVAS_PRESENT, NULL, 0);
}
/* Input and IPC only enqueue work. A bounded batch renders after both have
 * had a turn, so a stream of presents cannot monopolize the canvas. */
static bool render(int canvas, struct ui_rect region)
{
    (void)canvas;
    ui_damage_add(&desktop.damage, screen, region);
    return true;
}

static bool flush_damage(int canvas, int64_t now)
{
    if (!desktop.damage.count || now < desktop.next_frame) { return true; }
    for (unsigned i = 0; i < desktop.damage.count; ++i) {
        struct ui_rect clip = desktop.damage.area[i];
        if (!paint_region(canvas, clip)) { return false; }
        desktop.pixels_drawn += (unsigned)clip.w * (unsigned)clip.h;
    }
    desktop.damage.count = 0;
    ++desktop.frames;
    int64_t elapsed = uos_time_ms() - now;
    if (elapsed > 0) {
        desktop.render_ms += (uint64_t)elapsed;
        if ((uint64_t)elapsed > desktop.peak_ms) { desktop.peak_ms = (uint64_t)elapsed; }
    }
    /* Keep a 60 Hz ceiling under light load and back off outside drags when the
     * canvas needs more than half a frame to process the current batch. */
    desktop.next_frame = now + (desktop.drag < 0 && elapsed > 8 ? 34 : 17);
    return true;
}

static struct ui_rect combined(struct ui_rect a, struct ui_rect b)
{
    int x = a.x < b.x ? a.x : b.x, y = a.y < b.y ? a.y : b.y;
    int right = a.x + a.w > b.x + b.w ? a.x + a.w : b.x + b.w;
    int bottom = a.y + a.h > b.y + b.h ? a.y + a.h : b.y + b.h;
    return (struct ui_rect){x, y, right - x, bottom - y};
}
static void close_window(int slot)
{
    struct window *win = &desktop.windows[slot];
    (void)uos_munmap((void *)win->pixels, GUI_BYTES);
    *win = (struct window){0};
    if (desktop.drag == slot) { desktop.drag = -1; }
    if (desktop.capture == slot) { desktop.capture = -1; }
    if (desktop.focus == slot) { desktop.focus = top(); }
    ++desktop.closed;
}
static int open_window(const char *peer, const struct gui_message *request, int fd)
{
    struct uos_file_info info;
    if (fd < 0 || find(peer) >= 0 || uos_nfd_fstat((unsigned)fd, &info) || info.bytes != GUI_BYTES) { return -1; }
    unsigned slot = 0;
    while (slot < GUI_WINDOWS && desktop.windows[slot].live) { ++slot; }
    if (slot == GUI_WINDOWS) { return -1; }
    int64_t map = uos_mmap_fd(NULL, GUI_BYTES, UOS_READ, UOS_MAP_SHARED, (unsigned)fd, 0);
    if (map <= 0) { return -1; }
    struct window *win = &desktop.windows[slot];
    *win = (struct window){
        .pixels = (const void *)(uintptr_t)map,
        .rect = {10 + (int)slot * 34, 10 + (int)slot * 24, 118, 74},
        .order = ++desktop.sequence,
        .activity = uos_time_ms(),
        .desktop = desktop.workspace,
        .live = true,
        .workspace_slot = -1};
    for (unsigned i = 0; i < workspace.count; ++i) {
        const struct workspace_entry *entry = &workspace.entries[i];
        char expected[40];
        snprintf(expected, sizeof(expected), "ourgui.%llu", (unsigned long long)entry->pid);
        if (entry->pid > 0 && !strcmp(expected, peer)) {
            win->workspace_slot = (int)i;
            win->rect = entry->rect;
            win->minimized = entry->minimized;
            win->order = entry->order;
            win->desktop = entry->desktop;
            break;
        }
    }
    memcpy(win->peer, peer, strlen(peer) + 1);
    memcpy(win->title, request->text, sizeof(win->title));
    win->title[sizeof(win->title) - 1] = 0;
    if (!desktop.launcher) { desktop.focus = top(); }
    ++desktop.opened;
    unsigned live = count_windows();
    if (live > desktop.peak) { desktop.peak = live; }
    return (int)slot;
}
static struct ui_rect damage_rect(const struct window *win, const struct gui_message *request)
{
    int w = win->rect.w - 2, h = win->rect.h - TITLE - 1;
    int left = request->x * w / GUI_WIDTH, top = request->y * h / GUI_HEIGHT;
    int right = ((request->x + request->w) * w + GUI_WIDTH - 1) / GUI_WIDTH;
    int bottom = ((request->y + request->h) * h + GUI_HEIGHT - 1) / GUI_HEIGHT;
    return (struct ui_rect){win->rect.x + left + 1, win->rect.y + top + TITLE, right - left, bottom - top};
}
static bool receive(unsigned socket, int canvas)
{
    struct gui_message request;
    struct uos_local_message msg = {.data = (uintptr_t)&request, .bytes = sizeof(request), .fd = -1};
    int64_t bytes = uos_recvmsg(socket, &msg);
    if (bytes < 0) { return bytes == UOS_EAGAIN; }
    bool good = false;
    if (bytes == sizeof(request) && !msg.flags && *msg.name && request.version == GUI_VERSION) {
        int slot = find(msg.name);
        struct gui_message result = {.version = GUI_VERSION, .op = GUI_REPLY, .x = (int32_t)request.op};
        if (request.op == GUI_OPEN) {
            int previous = desktop.focus;
            slot = open_window(msg.name, &request, msg.fd);
            if (slot >= 0) {
                good = render(canvas, desktop.windows[slot].rect) && render(canvas, taskbar);
                if (previous >= 0 && previous != desktop.focus) {
                    struct ui_rect title = desktop.windows[previous].rect;
                    title.h = TITLE;
                    good = good && render(canvas, title);
                }
            }
        } else if (slot >= 0 && msg.fd < 0) {
            desktop.windows[slot].activity = uos_time_ms();
            if (request.op == GUI_PING) { return true; }
            if (canvas < 0 && request.op == GUI_CLIPBOARD_GET) {
                memcpy(result.text, desktop.clipboard, sizeof(result.text));
                result.w = desktop.clipboard_mime ? (int)desktop.clipboard_mime : CLIP_TEXT_UTF8;
                good = true;
            } else if (canvas < 0 && request.op == GUI_CLIPBOARD_SET) {
                const char *end = memchr(request.text, 0, sizeof(request.text));
                good = end && clip_valid((unsigned)request.w, request.text, (size_t)(end - request.text));
                if (good) {
                    memcpy(desktop.clipboard, request.text, sizeof(desktop.clipboard));
                    desktop.clipboard_mime = (unsigned)request.w;
                }
            } else if (request.op == GUI_CLOSE) {
                struct ui_rect old = desktop.windows[slot].rect;
                close_window(slot);
                good = render(canvas, old) && render(canvas, taskbar);
                if (desktop.focus >= 0) { (void)render(canvas, desktop.windows[desktop.focus].rect); }
            } else if (request.op == GUI_PRESENT && request.x >= 0 && request.x < GUI_WIDTH && request.y >= 0 &&
                       request.y < GUI_HEIGHT && request.w > 0 && request.w <= GUI_WIDTH - request.x && request.h > 0 &&
                       request.h <= GUI_HEIGHT - request.y) {
                const struct window *win = &desktop.windows[slot];
                struct ui_rect dirty = damage_rect(win, &request), covers[GUI_WINDOWS + 2];
                unsigned count = 0;
                desktop.pixels_requested += (unsigned)dirty.w * (unsigned)dirty.h;
                if (in_workspace(win) && !win->minimized) {
                    for (unsigned i = 0; i < GUI_WINDOWS; ++i) {
                        const struct window *front = &desktop.windows[i];
                        if (in_workspace(front) && !front->minimized && front->order > win->order) {
                            covers[count++] = front->rect;
                        }
                    }
                    if (desktop.launcher) { covers[count++] = menu; }
                    if (desktop.open_file) {
                        covers[count++] = (struct ui_rect){0, 0, CANVAS_WIDTH, 32};
                    } else if (*desktop.notice) {
                        covers[count++] = notice_area;
                    }
                    (void)ui_damage_visible(&desktop.damage, screen, dirty, covers, count);
                }
                good = true;
            }
        }
        result.status = !good;
        reply(socket, msg.name, &result);
    }
    if (msg.fd >= 0) { (void)uos_nfd_close((unsigned)msg.fd); }
    return true;
}
static int window_at(int x, int y)
{
    int slot = -1;
    for (unsigned i = 0; i < GUI_WINDOWS; ++i) {
        const struct window *win = &desktop.windows[i];
        if (in_workspace(win) && !win->minimized && ui_contains(win->rect, x, y) &&
            (slot < 0 || win->order > desktop.windows[slot].order)) {
            slot = (int)i;
        }
    }
    return slot;
}

static struct ui_rect window_content(const struct window *win)
{
    const struct ui_rect r = win->rect;
    return (struct ui_rect){r.x + 1, r.y + TITLE, r.w - 2, r.h - TITLE - 1};
}

static bool input(unsigned socket, int canvas, struct canvas_input event)
{
    bool repaint = false;
    if (event.kind == CANVAS_KEY) {
        int key = event.key;
        if (key == 15 && !desktop.open_file) {
            desktop.open_file = true;
            desktop.file_bytes = 0;
            desktop.file[0] = 0;
            desktop.launcher = false;
            return render(canvas, screen);
        }
        if (desktop.open_file) {
            if (key == 27) {
                desktop.open_file = false;
            } else if (key == '\n' || key == '\r') {
                open_association();
            } else if ((key == 8 || key == 127) && desktop.file_bytes) {
                desktop.file[--desktop.file_bytes] = 0;
            } else if (key >= 32 && key < 127 && desktop.file_bytes + 1 < sizeof(desktop.file)) {
                desktop.file[desktop.file_bytes++] = (char)key;
                desktop.file[desktop.file_bytes] = 0;
            }
            return render(canvas, (struct ui_rect){0, 0, CANVAS_WIDTH, 32});
        }
        if (*desktop.notice && (key == 27 || key == '\n' || key == '\r')) {
            desktop.notice[0] = 0;
            return render(canvas, notice_area);
        }
        if (key == 12 || (desktop.launcher && key == 27)) {
            desktop.launcher = !desktop.launcher;
            if (desktop.launcher) { refresh_launcher(); }
            return render(canvas, menu) && render(canvas, taskbar);
        }
        if (desktop.launcher) {
            if (key == UOS_KEY_UP || key == UOS_KEY_DOWN || key == '\t') {
                unsigned rows = launch_rows(), offset = key == UOS_KEY_UP ? rows - 1 : 1;
                desktop.launcher_row = (desktop.launcher_row + offset) % rows;
                return render(canvas, menu);
            }
            if (key == '\n' || key == '\r' || key == ' ') {
                launcher_select();
                return render(canvas, menu) && render(canvas, taskbar) && render(canvas, notice_area);
            }
            return true;
        }
        if (key == 7 || key == 20) { /* Ctrl+G switches; Ctrl+T takes the focused window along. */
            unsigned next = (desktop.workspace + 1) % WORKSPACES;
            if (key == 20 && desktop.focus >= 0) {
                struct window *win = &desktop.windows[desktop.focus];
                win->desktop = next;
                win->order = ++desktop.sequence;
                workspace_save(false);
            }
            desktop.workspace = next;
            desktop.focus = top();
            desktop.drag = desktop.capture = -1;
            return render(canvas, screen);
        }
        if (key == 23) {
            int previous = desktop.focus;
            for (unsigned i = 1; i <= GUI_WINDOWS; ++i) {
                unsigned slot = (unsigned)(desktop.focus + i + GUI_WINDOWS) % GUI_WINDOWS;
                struct window *win = &desktop.windows[slot];
                if (!in_workspace(win)) { continue; }
                win->order = ++desktop.sequence;
                win->minimized = false;
                desktop.focus = (int)slot;
                struct ui_rect changed = win->rect;
                if (previous >= 0) {
                    struct ui_rect title = desktop.windows[previous].rect;
                    title.h = TITLE;
                    changed = combined(changed, title);
                }
                return render(canvas, changed) && render(canvas, taskbar);
            }
            return true;
        }
    }
    if (event.kind == CANVAS_POINTER) {
        event.x = clamp(event.x, 0, CANVAS_WIDTH - 1);
        event.y = clamp(event.y, 0, CANVAS_HEIGHT - 1);
        bool pressed = (event.buttons & 1) != 0;
        bool pushed = pressed && !(desktop.buttons & 1);
        if (desktop.open_file) {
            desktop.buttons = event.buttons;
            if (!pushed || event.y < 32) { return true; }
            desktop.open_file = false;
            return render(canvas, (struct ui_rect){0, 0, CANVAS_WIDTH, 32});
        }
        if (pushed && *desktop.notice && ui_contains(notice_area, event.x, event.y)) {
            desktop.notice[0] = 0;
            desktop.buttons = event.buttons;
            return render(canvas, notice_area);
        }
        if (pushed && event.y >= WORK_HEIGHT && event.x >= CANVAS_WIDTH - LAUNCH_WIDTH) {
            desktop.launcher = !desktop.launcher;
            desktop.buttons = event.buttons;
            if (desktop.launcher) { refresh_launcher(); }
            return render(canvas, menu) && render(canvas, taskbar);
        }
        if (desktop.launcher) {
            desktop.buttons = event.buttons;
            if (!pushed) { return true; }
            if (ui_contains(menu, event.x, event.y)) {
                desktop.launcher_row = (unsigned)(event.y - menu.y) / LAUNCH_ROW;
                launcher_select();
            } else {
                desktop.launcher = false;
            }
            return render(canvas, menu) && render(canvas, taskbar) && render(canvas, notice_area);
        }
        if (pushed) {
            desktop.capture = -1;
            if (event.y >= WORK_HEIGHT && event.x >= 0 && event.x < CANVAS_WIDTH) {
                unsigned slot = (unsigned)event.x / TAB_WIDTH;
                if (slot < GUI_WINDOWS && in_workspace(&desktop.windows[slot])) {
                    struct window *win = &desktop.windows[slot];
                    win->minimized = false;
                    win->order = ++desktop.sequence;
                    desktop.focus = (int)slot;
                }
                workspace_save(false);
                desktop.buttons = event.buttons;
                return render(canvas, screen);
            }
            int slot = window_at(event.x, event.y);
            desktop.focus = slot;
            if (slot >= 0) {
                struct window *win = &desktop.windows[slot];
                win->order = ++desktop.sequence;
                if (event.y < win->rect.y + TITLE && event.x >= win->rect.x + win->rect.w - 20) {
                    if (event.x >= win->rect.x + win->rect.w - 10) {
                        struct gui_message close = {
                            .version = GUI_VERSION,
                            .op = GUI_INPUT,
                            .event = {.kind = CANVAS_KEY, .key = CANVAS_CLOSE}};
                        reply(socket, win->peer, &close);
                    } else {
                        win->minimized = true;
                        desktop.focus = top();
                        workspace_save(false);
                    }
                    desktop.buttons = event.buttons;
                    return render(canvas, screen);
                }
                desktop.resize = event.x >= win->rect.x + win->rect.w - 8 && event.y >= win->rect.y + win->rect.h - 8;
                if (desktop.resize || event.y < win->rect.y + TITLE) {
                    desktop.drag = slot;
                    desktop.drag_started = uos_time_ms();
                    desktop.drag_first_frame = desktop.frames;
                    desktop.x = event.x - win->rect.x;
                    desktop.y = event.y - win->rect.y;
                } else {
                    desktop.capture = slot;
                }
            }
            repaint = true;
        }
        if (pressed && desktop.drag >= 0) {
            struct ui_rect *win = &desktop.windows[desktop.drag].rect;
            struct ui_rect old = *win;
            if (desktop.resize) {
                win->w = clamp(event.x - win->x + 1, 48, CANVAS_WIDTH - win->x);
                win->h = clamp(event.y - win->y + 1, 32, WORK_HEIGHT - win->y);
            } else {
                win->x = clamp(event.x - desktop.x, 0, CANVAS_WIDTH - win->w);
                win->y = clamp(event.y - desktop.y, 0, WORK_HEIGHT - win->h);
            }
            if (!render(canvas, combined(old, *win))) { return false; }
        }
        if (!pressed && desktop.drag >= 0) {
            int64_t elapsed = uos_time_ms() - desktop.drag_started;
            if (!desktop.resize && elapsed >= 1000) {
                printf(
                    "guicomp: drag frames=%llu elapsed_ms=%llu\n",
                    (unsigned long long)(desktop.frames - desktop.drag_first_frame), (unsigned long long)elapsed);
            }
            desktop.drag = -1;
            workspace_save(false);
            desktop.buttons = event.buttons;
            return render(canvas, screen);
        }
        desktop.buttons = event.buttons;
    }
    bool gesture = event.kind == CANVAS_SCROLL || event.kind == CANVAS_ZOOM;
    int target = event.kind == CANVAS_POINTER ? desktop.capture : desktop.focus;
    if (gesture) {
        if (desktop.launcher || desktop.open_file || event.y >= WORK_HEIGHT) { return true; }
        target = window_at(event.x, event.y);
        if (target < 0 || !ui_contains(window_content(&desktop.windows[target]), event.x, event.y)) { return true; }
    }
    if (event.kind == CANVAS_POINTER && target < 0 && !event.buttons && desktop.focus >= 0) {
        if (ui_contains(window_content(&desktop.windows[desktop.focus]), event.x, event.y)) { target = desktop.focus; }
    }
    if (event.kind == CANVAS_POINTER && !(event.buttons & 1)) { desktop.capture = -1; }
    if (target >= 0 && desktop.drag < 0) {
        struct window *win = &desktop.windows[target];
        if (gesture || event.kind == CANVAS_POINTER) {
            const struct ui_rect content = window_content(win);
            event.x = clamp((event.x - content.x) * GUI_WIDTH / content.w, 0, GUI_WIDTH - 1);
            event.y = clamp((event.y - content.y) * GUI_HEIGHT / content.h, 0, GUI_HEIGHT - 1);
        }
        struct gui_message message = {.version = GUI_VERSION, .op = GUI_INPUT, .event = event};
        reply(socket, win->peer, &message);
    }
    return !repaint || render(canvas, screen);
}
int app_main(void)
{
    char option[12];
    bool headless = uos_argc() == 2 && uos_arg(1, option, sizeof(option)) > 0 && !strcmp(option, "check");
    bool restore = uos_argc() == 3 && uos_arg(1, option, sizeof(option)) > 0 && !strcmp(option, "workspace") &&
        uos_arg(2, workspace.path, sizeof(workspace.path)) > 0;
    if (uos_argc() != 1 && !headless && !restore) { return 2; }
    int64_t socket = uos_socket(UOS_AF_UNIX, UOS_SOCK_DGRAM, 0), canvas = -1;
    if (socket < 0 || uos_bind((unsigned)socket, GUI_SERVER)) { return 1; }
    if (!headless) {
        canvas = uos_nfd_open("/dev/canvas", UOS_WRITE | UOS_CLOEXEC);
        if (canvas < 0 || uos_ioctl((unsigned)canvas, UOS_IOCTL_CANVAS_BEGIN, NULL, 0)) { return 1; }
    }
    desktop.focus = desktop.drag = desktop.capture = -1;
    if (!restore) { (void)strlcpy(workspace.path, "/data/desktop.workspace", sizeof(workspace.path)); }
    if (restore) {
        workspace_load();
        workspace_start();
    }
    bool ok = render((int)canvas, screen);
    uos_puts("guicomp: ready\n");
    int64_t deadline = headless ? uos_time_ms() + 9000 : INT64_MAX;
    while (ok && uos_time_ms() < deadline && (!headless || desktop.closed < 2)) {
        struct uos_poll_fd poll = {.fd = (unsigned)socket, .events = UOS_EVENT_READ};
        int64_t remaining = desktop.next_frame - uos_time_ms();
        unsigned wait = desktop.damage.count ? (remaining > 0 ? (unsigned)remaining : 0) : desktop.drag >= 0 ? 8 : 25;
        int64_t ready = uos_poll(&poll, 1, wait);
        if (ready < 0) { break; }
        for (unsigned n = 0; n < 8 && ready > 0 && ok; ++n) {
            ok = receive((unsigned)socket, (int)canvas);
            ready = uos_poll(&poll, 1, 0);
        }
        int64_t now = uos_time_ms();
        for (unsigned i = 0; i < workspace.count; ++i) {
            struct workspace_entry *entry = &workspace.entries[i];
            struct uos_child_info child;
            if (entry->pid > 0 && !uos_child_poll(entry->pid, &child) && child.finished) {
                if (uos_wait(entry->pid)) {
                    snprintf(desktop.notice, sizeof(desktop.notice), "Failed %.21s", entry->command);
                    ok = ok && render((int)canvas, notice_area);
                }
                entry->pid = 0;
            }
        }
        for (unsigned i = 0; i < GUI_WINDOWS; ++i) {
            if (desktop.windows[i].live && now - desktop.windows[i].activity > 6000) {
                close_window((int)i);
                ok = ok && render((int)canvas, screen);
            }
        }
        if (canvas >= 0) {
            struct canvas_input event;
            for (unsigned n = 0;
                 n < 16 && ok && !uos_ioctl((unsigned)canvas, UOS_IOCTL_CANVAS_INPUT, &event, sizeof(event)); ++n) {
                ok = input((unsigned)socket, (int)canvas, event);
            }
        }
        if (ok) { ok = flush_damage((int)canvas, uos_time_ms()); }
    }
    bool passed = ok && desktop.peak >= 2 && desktop.closed == 2;
    for (unsigned i = 0; i < GUI_WINDOWS; ++i) {
        if (desktop.windows[i].live) { close_window((int)i); }
    }
    (void)uos_nfd_close((unsigned)socket);
    if (canvas >= 0) { (void)uos_nfd_close((unsigned)canvas); }
    if (headless && passed) {
        printf(
            "guicomp: frames=%llu pixels=%llu requested=%llu render_ms=%llu peak_ms=%llu\n",
            (unsigned long long)desktop.frames, (unsigned long long)desktop.pixels_drawn,
            (unsigned long long)desktop.pixels_requested, (unsigned long long)desktop.render_ms,
            (unsigned long long)desktop.peak_ms);
        uos_puts("PASS: two GUI clients shared surfaces and closed cleanly.\n");
    }
    return (headless ? passed : ok) ? 0 : 1;
}
