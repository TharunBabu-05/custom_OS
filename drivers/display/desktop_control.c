
#include "desktop_control.h"
#include "desktop_clipboard.h"
#include "console.h"
#include "vfs.h"
#include "vector_path.h"
#include "tcp.h"
#include "process.h"
#include "namespace.h"
#include <string.h>

enum { TASKS, HEX, SETTINGS, NETWORK, SERVICES, CONTENT_ROWS = 11, HEX_ROWS = 12, HEX_COLUMNS = 16 };
static const struct ui_rect panel = {258, 134, 662, 392};
static const struct ui_rect menu = {276, 174, 626, 27};
static const struct ui_rect path_box = {276, 216, 490, 26};
static const struct ui_rect scrollbar = {885, 263, 16, 222};
static const char *const tabs[] = {"Task Manager", "Hex Viewer", "System Settings"};
static bool prefix(const char *line, const char *name)
{
    while (*name) {
        if (*line++ != *name++) { return false; }
    }
    return true;
}
static struct {
    char path[RAMFS_PATH_MAX], opened[RAMFS_PATH_MAX];
    struct ui_textbox field;
    char tasks[4096];
    unsigned index[128], total, first, tab;
    unsigned vt, service, service_count;
    bool lock_requested, service_pending;
    uint64_t pid;
    const char *notice;
    char service_names[SERVICE_LIMIT][SERVICE_NAME_MAX + 1];
    bool service_enabled[SERVICE_LIMIT];
    uint32_t offset, length;
    unsigned char hex[HEX_ROWS * HEX_COLUMNS];
    size_t hex_bytes;
    bool typing, hex_ok, hex_error;
} control;
void desktop_control_terminal(unsigned vt) { control.vt = vt; }
bool desktop_control_take_lock(void)
{
    bool requested = control.lock_requested;
    control.lock_requested = false;
    return requested;
}

static uint64_t task_id(unsigned index)
{
    if (!index || index >= control.total) { return 0; }
    const char *p = control.tasks + control.index[index];
    uint64_t pid = 0;
    while (*p >= '0' && *p <= '9') { pid = pid * 10 + (unsigned)(*p++ - '0'); }
    return pid;
}

static void service_action(bool restart)
{
    if (control.service_pending || control.service >= control.service_count) { return; }
    const char *name = control.service_names[control.service];
    control.notice = process_desktop_service_request(control.vt, name, restart);
    control.service_pending = !control.notice;
    if (control.service_pending) { control.notice = restart ? "Restart queued" : "Stop queued"; }
    (void)desktop_control_refresh();
}

struct ui_rect desktop_control_bounds(void) { return panel; }

void desktop_control_reset(void)
{
    memset(&control, 0, sizeof(control));
    static const char initial[] = "/etc/hostname";
    memcpy(control.path, initial, sizeof(initial));
    control.field = (struct ui_textbox){control.path, sizeof(control.path), sizeof(initial) - 1, 0};
}

static void hex_read(void)
{
    control.hex_bytes = 0;
    control.hex_error =
        vfs_read(control.opened, control.offset, control.hex, sizeof(control.hex), &control.hex_bytes) != FS_OK;
}

static bool hex_open(void)
{
    control.offset = 0;
    char resolved[RAMFS_PATH_MAX];
    bool folder;
    control.hex_ok = vfs_resolve("/", control.path, resolved, &folder) == FS_OK && !folder &&
        vfs_file_size(resolved, &control.length) == FS_OK && !vfs_virtual(resolved);
    if (control.hex_ok) {
        unsigned n = 0;
        while (resolved[n]) { ++n; }
        memcpy(control.path, resolved, n + 1);
        control.field.caret = n;
        control.field.view = 0;
        memcpy(control.opened, resolved, n + 1);
        hex_read();
    }
    return control.hex_ok;
}

static const char *digits = "0123456789ABCDEF";
static void hex_address(char *out, uint32_t value)
{
    for (unsigned i = 0; i < 8; ++i) { out[i] = digits[(value >> (28 - i * 4)) & 15]; }
}

static void draw_hex(const struct ui *ui)
{
    ui_textbox_draw(ui, path_box, &control.field, control.typing);
    (void)ui_button(ui, (struct ui_rect){776, 216, 68, 26}, "Open", false, -1, -1);
    (void)ui_button(ui, (struct ui_rect){851, 216, 51, 26}, "Next", false, -1, -1);
    if (!control.hex_ok) {
        ui_label(ui, 276, 263, "Enter the path of a regular file.", 76);
        return;
    }
    if (control.hex_error) {
        ui_label(ui, 276, 263, "File read failed.", 76);
        return;
    }
    for (unsigned at = 0; at < control.hex_bytes; at += HEX_COLUMNS) {
        char text[76];
        memset(text, ' ', sizeof(text));
        text[75] = 0;
        hex_address(text, control.offset + at);
        for (unsigned i = 0; i < HEX_COLUMNS && at + i < control.hex_bytes; ++i) {
            unsigned ch = control.hex[at + i];
            text[10 + i * 3] = digits[ch >> 4];
            text[11 + i * 3] = digits[ch & 15];
            text[59 + i] = (char)(ch >= 32 && ch < 127 ? ch : '.');
        }
        ui_label(ui, 276, 265 + (int)(at / HEX_COLUMNS) * 17, text, 75);
    }
    const char *help = control.length ? "Page Up / Page Down to move through the file" : "Empty file";
    ui_label(ui, 276, 494, help, 76);
}

bool desktop_control_refresh(void)
{
    if (control.tab == NETWORK) { return true; }
    if (control.tab == SERVICES) {
        if (control.service_pending) {
            const char *result = process_desktop_service_result();
            if (result) {
                control.notice = result;
                control.service_pending = false;
            }
        }
        control.service_count = process_desktop_services(control.service_names, control.service_enabled, SERVICE_LIMIT);
        if (control.service >= control.service_count) { control.service = 0; }
        return true;
    }
    if (control.tab != TASKS) { return false; }
    size_t bytes = 0;
    if (vfs_read("/proc/processes-long", 0, control.tasks, sizeof(control.tasks) - 1, &bytes) != FS_OK) { bytes = 0; }
    control.tasks[bytes] = 0;
    control.total = 0;
    unsigned at = 0;
    while (at < bytes && control.total < sizeof(control.index) / sizeof(control.index[0])) {
        control.index[control.total++] = at;
        while (at < bytes && control.tasks[at] != '\n') { ++at; }
        if (at < bytes) { control.tasks[at++] = 0; }
    }
    unsigned max = control.total > CONTENT_ROWS ? control.total - CONTENT_ROWS : 0;
    if (control.first > max) { control.first = max; }
    return true;
}
static void ip_text(char out[16], const uint8_t ip[4])
{
    unsigned at = 0;
    for (unsigned i = 0; i < 4; ++i) {
        if (i) { out[at++] = '.'; }
        unsigned n = ip[i];
        if (n >= 100) { out[at++] = (char)('0' + n / 100); }
        if (n >= 10) { out[at++] = (char)('0' + n / 10 % 10); }
        out[at++] = (char)('0' + n % 10);
    }
    out[at] = 0;
}
static void draw_network(const struct ui *ui)
{
    ui_label(ui, 276, 216, "Network diagnostics", 36);
    (void)ui_button(ui, (struct ui_rect){790, 215, 108, 26}, "Back", false, -1, -1);
    for (unsigned i = 0; i < NET_LINK_COUNT; ++i) {
        struct tcp_link_info info;
        if (!tcp_link_info((enum net_link_id)i, &info)) { continue; }
        int y = 255 + (int)i * 116;
        char ip[16];
        ui_label(ui, 276, y, i ? "Wi-Fi / backup" : "Primary / wired", 25);
        ui_label(ui, 490, y, info.online ? "IPv4 ready" : "Offline - check link and DHCP", 40);
        ui_label(ui, 276, y + 20, "Address", 16);
        ip_text(ip, info.address);
        ui_label(ui, 460, y + 20, ip, 16);
        ui_label(ui, 276, y + 40, "Default gateway", 20);
        ip_text(ip, info.gateway);
        ui_label(ui, 460, y + 40, ip, 16);
        ui_label(ui, 276, y + 60, "DNS resolver", 20);
        ip_text(ip, info.resolver);
        ui_label(ui, 460, y + 60, ip, 16);
        const char *failure = info.last_error == UOS_ENETDOWN ? "Last failure: link down"
            : info.last_error == UOS_ETIMEDOUT                ? "Last failure: TCP timeout"
            : info.last_error == UOS_EHOSTUNREACH             ? "Last failure: neighbor unreachable"
            : info.last_error == UOS_ECONNRESET               ? "Last failure: connection reset"
            : info.last_error                                 ? "Last failure: inspect netdiag"
            : info.routed                                     ? "Default route available"
                                                              : "No default route";
        ui_label(ui, 276, y + 80, failure, 75);
    }
}

void desktop_control_draw(const struct ui *ui, const struct desktop_settings *settings)
{
    if (settings->shadows) { ui_box(ui, (struct ui_rect){panel.x + 7, panel.y + 7, panel.w, panel.h}, 0x03050c, 155); }
    ui_box(ui, panel, 0x1c2d42, 255);
    ui_box(ui, (struct ui_rect){panel.x, panel.y, panel.w, 28}, 0x26548a, 255);
    vector_icon(ui, (struct ui_rect){panel.x + 9, panel.y + 6, 16, 16}, DESKTOP_SETTINGS, 0xd2e8fc);
    ui_label(ui, panel.x + 32, panel.y + 10, "Control Center", 24);
    (void)ui_button(ui, (struct ui_rect){panel.x + panel.w - 31, panel.y + 3, 26, 22}, "X", false, -1, -1);
    (void)ui_menu(ui, menu, tabs, 3, control.tab, -1, -1);
    if (control.tab == SERVICES) {
        ui_label(ui, 276, 226, "Services", 20);
        for (unsigned i = 0; i < control.service_count; ++i) {
            int y = 258 + (int)i * 29;
            (void)ui_button(
                ui, (struct ui_rect){276, y, 215, 24}, control.service_names[i], i == control.service, -1, -1);
            ui_label(ui, 515, y + 7, control.service_enabled[i] ? "Enabled" : "Stopped or failed", 24);
        }
        (void)ui_button(ui, (struct ui_rect){276, 394, 100, 26}, "Restart", false, -1, -1);
        (void)ui_button(ui, (struct ui_rect){386, 394, 100, 26}, "Stop", false, -1, -1);
        ui_label(ui, 276, 440, control.notice ? control.notice : "Up/Down selects, R restarts, S stops", 60);
        return;
    }
    if (control.tab == NETWORK) {
        draw_network(ui);
        return;
    }
    if (control.tab == HEX) {
        draw_hex(ui);
        return;
    }
    if (control.tab == SETTINGS) {
        ui_label(ui, 276, 226, "Window shadows", 24);
        (void)ui_button(
            ui, (struct ui_rect){460, 216, 78, 27}, settings->shadows ? "On" : "Off", settings->shadows, -1, -1);
        ui_label(ui, 276, 273, "Refresh limit", 24);
        (void)ui_button(ui, (struct ui_rect){460, 263, 78, 27}, "15 Hz", settings->refresh_hz == 15, -1, -1);
        (void)ui_button(ui, (struct ui_rect){546, 263, 78, 27}, "30 Hz", settings->refresh_hz == 30, -1, -1);
        (void)ui_button(ui, (struct ui_rect){632, 263, 78, 27}, "60 Hz", settings->refresh_hz == 60, -1, -1);
        ui_label(ui, 276, 312, "Refresh changes: Enter keeps, Esc reverts.", 64);
        ui_label(ui, 276, 334, "Preview expires after 15 seconds.", 64);
        (void)ui_button(ui, (struct ui_rect){276, 372, 220, 28}, "Network diagnostics", false, -1, -1);
        (void)ui_button(ui, (struct ui_rect){510, 372, 155, 28}, "Lock session", false, -1, -1);
        return;
    }
    ui_label(ui, 276, 224, "Live process inventory", 42);
    (void)ui_button(ui, (struct ui_rect){760, 216, 116, 26}, "Services", false, -1, -1);
    for (unsigned i = 0; i < CONTENT_ROWS && control.first + i < control.total; ++i) {
        if (control.pid && task_id(control.first + i) == control.pid) {
            ui_box(ui, (struct ui_rect){272, 256 + (int)i * 17, 604, 16}, 0x3266a2, 255);
        }
        ui_label(ui, 276, 260 + (int)i * 17, control.tasks + control.index[control.first + i], 75);
    }
    if (!control.total) { ui_label(ui, 276, 263, "No running processes", 48); }
    ui_scrollbar(ui, scrollbar, control.first, control.total, CONTENT_ROWS);
    if (control.pid) {
        char status[512] = {0};
        struct proc_output out = {.data = status, .capacity = sizeof(status) - 8};
        if (process_proc_write(control.pid, false, &out)) {
            for (char *p = status; *p; ++p) {
                if (*p != '\n') { continue; }
                if (prefix(p + 1, "VmRSS:\t")) {
                    char memory[24];
                    unsigned n = 0;
                    for (const char *q = p + 8; *q && *q != '\n' && n < sizeof(memory) - 1; ++q) { memory[n++] = *q; }
                    memory[n] = 0;
                    ui_label(ui, 490, 465, "RSS", 6);
                    ui_label(ui, 535, 465, memory, 24);
                }
                if (prefix(p + 1, "Exit: ")) {
                    ui_label(ui, 276, 465, p + 1, 24);
                    break;
                }
            }
        }
    }
    (void)ui_button(ui, (struct ui_rect){276, 481, 112, 26}, "Stop task", false, -1, -1);
    ui_label(ui, 406, 490, control.notice ? control.notice : "Up/Down selects, S stops", 55);
}

static void stop_task(void)
{
    if (!control.pid) {
        control.notice = "Select a task first";
        return;
    }
    int64_t r = process_desktop_stop_task(control.vt, control.pid);
    control.notice = r == UOS_EACCES ? "Administrator required" : r ? "Task unavailable" : "Stop requested";
}

static void hex_page(bool previous)
{
    unsigned size = HEX_ROWS * HEX_COLUMNS;
    if (!control.hex_ok) { return; }
    if (previous) {
        control.offset = control.offset >= size ? control.offset - size : 0;
    } else if (control.offset < control.length && control.length - control.offset > size) {
        control.offset += size;
    }
    hex_read();
}

bool desktop_control_click(int x, int y, struct desktop_settings *settings, bool *open)
{
    if (!ui_contains(panel, x, y)) { return false; }
    if (y < panel.y + 28 && x >= panel.x + panel.w - 34) {
        *open = false;
        return true;
    }
    unsigned tab = ui_contains(menu, x, y) ? ui_menu(NULL, menu, tabs, 3, control.tab, x, y) : 3;
    if (tab < 3) {
        control.tab = tab;
        control.typing = false;
        control.notice = NULL;
        if (tab == TASKS) { (void)desktop_control_refresh(); }
        if (tab == HEX && !control.hex_ok) { (void)hex_open(); }
    } else if (control.tab == SERVICES) {
        if (y >= 258 && y < 258 + (int)control.service_count * 29) { control.service = (unsigned)(y - 258) / 29; }
        if (y >= 394 && y < 420 && x < 486) { service_action(x < 381); }
    } else if (control.tab == TASKS && y >= 216 && y < 242 && x >= 760) {
        control.tab = SERVICES;
        control.notice = NULL;
        (void)desktop_control_refresh();
    } else if (control.tab == TASKS && y >= 481 && y < 507 && x < 388) {
        stop_task();
    } else if (control.tab == TASKS && y >= 256 && y < 256 + CONTENT_ROWS * 17 && x < 885) {
        control.pid = task_id(control.first + (unsigned)(y - 256) / 17);
        control.notice = NULL;
    } else if (control.tab == SETTINGS) {
        if (ui_contains((struct ui_rect){510, 372, 155, 28}, x, y)) { control.lock_requested = true; }
        if (ui_contains((struct ui_rect){276, 372, 220, 28}, x, y)) {
            control.tab = NETWORK;
            return true;
        }
        if (ui_contains((struct ui_rect){460, 216, 78, 27}, x, y)) { settings->shadows = !settings->shadows; }
        for (unsigned i = 0; i < 3; ++i) {
            if (ui_contains((struct ui_rect){460 + 86 * (int)i, 263, 78, 27}, x, y)) {
                settings->refresh_hz = 15u << i;
            }
        }
    } else if (control.tab == NETWORK) {
        if (ui_contains((struct ui_rect){790, 215, 108, 26}, x, y)) { control.tab = SETTINGS; }
    } else if (control.tab == HEX) {
        control.typing = ui_contains(path_box, x, y);
        if (control.typing) { (void)ui_textbox_key(&control.field, UI_END); }
        if (ui_contains((struct ui_rect){776, 216, 68, 26}, x, y)) { (void)hex_open(); }
        if (ui_contains((struct ui_rect){851, 216, 51, 26}, x, y)) { hex_page(false); }
    } else if (ui_contains(scrollbar, x, y)) {
        control.first = ui_scroll_to(scrollbar, y, control.total, CONTENT_ROWS);
    }
    return true;
}

bool desktop_control_key(int key)
{
    if (key == 9) {
        control.tab = control.tab == TASKS ? SERVICES
            : control.tab == SERVICES      ? HEX
            : control.tab == HEX           ? SETTINGS
                                           : TASKS;
        control.typing = control.tab == HEX;
        control.notice = NULL;
        (void)desktop_control_refresh();
        return true;
    }
    if (control.tab == SERVICES) {
        if (key == CONSOLE_KEY_UP && control.service) { --control.service; }
        if (key == CONSOLE_KEY_DOWN && control.service + 1 < control.service_count) { ++control.service; }
        if (key == 'r' || key == 's') { service_action(key == 'r'); }
        return true;
    }
    if (control.tab == TASKS && (key == CONSOLE_KEY_UP || key == CONSOLE_KEY_DOWN || key == 's')) {
        if (key == 's') {
            stop_task();
            return true;
        }
        unsigned row = 1;
        for (unsigned i = 1; i < control.total; ++i) {
            if (control.pid && control.pid == task_id(i)) {
                row = key == CONSOLE_KEY_UP ? (i > 1 ? i - 1 : i) : (i + 1 < control.total ? i + 1 : i);
                break;
            }
        }
        control.pid = task_id(row);
        if (row < control.first) {
            control.first = row;
        } else if (row >= control.first + CONTENT_ROWS) {
            control.first = row - CONTENT_ROWS + 1;
        }
        return true;
    }
    if (control.tab == TASKS && (key == CONSOLE_KEY_PAGE_UP || key == CONSOLE_KEY_PAGE_DOWN)) {
        unsigned max = control.total > CONTENT_ROWS ? control.total - CONTENT_ROWS : 0;
        if (key == CONSOLE_KEY_PAGE_UP) {
            control.first = control.first > CONTENT_ROWS ? control.first - CONTENT_ROWS : 0;
        } else {
            control.first = max - control.first < CONTENT_ROWS ? max : control.first + CONTENT_ROWS;
        }
        return true;
    }
    if (control.tab != HEX) { return false; }
    if (key == CONSOLE_KEY_PAGE_DOWN || key == CONSOLE_KEY_PAGE_UP) {
        hex_page(key == CONSOLE_KEY_PAGE_UP);
        return true;
    }
    if (!control.typing) { return false; }
    if (key == '\n' || key == '\r') {
        control.typing = false;
        (void)hex_open();
        return true;
    }
    if (key == CONSOLE_KEY_LEFT) {
        key = UI_LEFT;
    } else if (key == CONSOLE_KEY_RIGHT) {
        key = UI_RIGHT;
    } else if (key == CONSOLE_KEY_HOME) {
        key = UI_HOME;
    } else if (key == CONSOLE_KEY_END) {
        key = UI_END;
    } else if (key == CONSOLE_KEY_DELETE) {
        key = UI_DELETE;
    } else if (key == 127) {
        key = UI_BACKSPACE;
    }
    return ui_textbox_key(&control.field, key);
}
