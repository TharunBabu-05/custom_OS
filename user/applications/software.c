#include "gui_client.h"
#include "libc.h"

enum { SOFTWARE_ROWS = 16 };
struct software {
    struct uos_pkg_row rows[SOFTWARE_ROWS];
    struct uos_pkg_report preview;
    unsigned count, selected, action, detail;
    bool installed, searching, details;
    char query[24], status[40];
};

static int64_t request(
    unsigned op, unsigned index, const struct uos_pkg_row *row, const unsigned char *plan,
    struct uos_pkg_report *report)
{
    struct uos_release_request args = {.flags = index, .cut_step = op >= UOS_REL_PKG_APPLY};
    if (row) {
        memcpy(args.target, row->name, sizeof(row->name));
        memcpy(args.version, row->version, sizeof(row->version));
    }
    if (plan) { memcpy(args.pin, plan, sizeof(args.pin)); }
    return uos_call4(UOS_SYS_RELEASE, op, (uintptr_t)&args, (uintptr_t)report, report ? sizeof(*report) : 0);
}

static const char *failure(int64_t result)
{
    if (result == UOS_EACCES) { return "Admin only"; }
    if (result == UOS_EAGAIN) { return "List changed"; }
    if (result == UOS_ENOSPC) { return "Storage full"; }
    if (result == UOS_EROFS) { return "Data read only"; }
    if (result == UOS_EBUSY) { return "Package busy"; }
    return "Check or rollback";
}

static void refresh(struct software *s)
{
    s->selected = s->count = 0;
    s->status[0] = 0;
    unsigned op = s->installed ? UOS_REL_PKG_INSTALLED : UOS_REL_PKG_AVAILABLE;
    for (unsigned index = 0; index < SOFTWARE_ROWS;) {
        struct uos_pkg_report report;
        int64_t result = request(op, index, NULL, NULL, &report);
        if (result) {
            if (result != UOS_ENOENT) {
                snprintf(s->status, sizeof(s->status), "%s", failure(result));
            } else if (!index) {
                snprintf(s->status, sizeof(s->status), "%s", s->installed ? "No apps" : "No catalog");
            }
            break;
        }
        if (!report.count || report.count > UOS_PKG_PLAN_ROWS || report.count > SOFTWARE_ROWS - index) { break; }
        for (unsigned i = 0; i < report.count; ++i) {
            if (!*s->query || strstr(report.rows[i].name, s->query)) { s->rows[s->count++] = report.rows[i]; }
        }
        index += report.count;
        if (!s->installed && report.count < UOS_PKG_PLAN_ROWS) { break; }
    }
}

static void row(struct gui_client *gui, unsigned y, const char *text, bool accent)
{ gui_text_scaled(gui->pixels, 0, y, text, accent ? 0xffe0 : 0xffff, 8); }

static bool show(struct gui_client *gui, const struct software *s)
{
    memset(gui->pixels, 0, GUI_BYTES);
    char label[48];
    const struct uos_pkg_row *entry = s->count ? &s->rows[s->selected] : NULL;
    if (s->searching) {
        row(gui, 0, "Search", true);
        row(gui, 8, s->query, false);
        row(gui, 24, "Enter / Esc", false);
    } else if (s->details && entry) {
        if (s->action == UOS_REL_PKG_APPLY || s->action == UOS_REL_PKG_INSTALLED) {
            unsigned d = s->detail;
            if (d < s->preview.count) {
                const struct uos_pkg_row *dep = &s->preview.rows[d];
                row(gui, 0,
                    s->action == UOS_REL_PKG_INSTALLED ? (d ? "Dependency" : "Installed")
                                                       : (dep->stage ? "Stage" : "Keep"),
                    true);
                row(gui, 8, dep->name, false);
                row(gui, 16, dep->version, false);
            } else if (d < s->preview.count + 16) {
                unsigned at = d - s->preview.count;
                const unsigned char *fingerprint = at < 8 ? s->preview.signer : s->preview.catalog;
                at = (at % 8) * 4;
                snprintf(
                    label, sizeof(label), "%02x%02x%02x%02x", fingerprint[at], fingerprint[at + 1], fingerprint[at + 2],
                    fingerprint[at + 3]);
                row(gui, 0, d - s->preview.count < 8 ? "Signer" : "Catalog", true);
                row(gui, 8, label, false);
                snprintf(label, sizeof(label), "Part %u/8", at / 4 + 1);
                row(gui, 16, label, false);
            } else if (s->action == UOS_REL_PKG_APPLY) {
                row(gui, 0, "Stage bytes", true);
                snprintf(label, sizeof(label), "%llu", (unsigned long long)s->preview.stage_bytes);
                row(gui, 8, label, false);
            }
        } else {
            row(gui, 0, s->action == UOS_REL_PKG_REMOVE ? "Remove" : "Rollback", true);
            row(gui, 8, entry->name, false);
            row(gui, 16, entry->version, false);
        }
        row(gui, 24, s->action == UOS_REL_PKG_INSTALLED ? "Esc close" : "Y confirm  Esc", true);
    } else {
        snprintf(
            label, sizeof(label), "%s %u/%u", s->installed ? "Local" : "Catalog", entry ? s->selected + 1 : 0,
            s->count);
        row(gui, 0, label, true);
        if (entry) {
            row(gui, 8, entry->name, false);
            row(gui, 16, entry->version, false);
        }
        row(gui, 24, *s->status ? s->status : s->installed ? "R remove B back" : "Enter preview", true);
    }
    return gui_present(gui, (struct ui_rect){0, 0, GUI_WIDTH, GUI_HEIGHT});
}

static void select_action(struct software *s, unsigned action)
{
    if (!s->count) { return; }
    if (action == UOS_REL_PKG_APPLY || action == UOS_REL_PKG_INSTALLED) {
        unsigned operation = action == UOS_REL_PKG_APPLY ? UOS_REL_PKG_PREVIEW : action;
        int64_t result = request(operation, 0, &s->rows[s->selected], NULL, &s->preview);
        if (result) {
            snprintf(s->status, sizeof(s->status), "%s", failure(result));
            return;
        }
    }
    s->detail = 0;
    s->details = true;
    s->action = action;
}

static void operate(struct software *s, int key)
{
    if (s->searching) {
        size_t length = strlen(s->query);
        if (key == 27 || key == '\n' || key == '\r') {
            s->searching = false;
            refresh(s);
        } else if ((key == 8 || key == 127) && length) {
            s->query[length - 1] = 0;
        } else if (key >= 32 && key <= 126 && length + 1 < sizeof(s->query)) {
            s->query[length] = (char)key;
            s->query[length + 1] = 0;
        }
    } else if (s->details) {
        if (key == 27) {
            s->details = false;
        } else if ((key == UOS_KEY_DOWN || key == UOS_KEY_RIGHT) &&
                   s->detail + 1 < s->preview.count + 16 + (s->action == UOS_REL_PKG_APPLY)) {
            ++s->detail;
        } else if ((key == UOS_KEY_UP || key == UOS_KEY_LEFT) && s->detail) {
            --s->detail;
        } else if (key == 'y' && s->action != UOS_REL_PKG_INSTALLED) {
            struct uos_pkg_row selected = s->rows[s->selected];
            int64_t result = request(s->action, 0, &selected, s->preview.plan, NULL);
            s->details = false;
            if (result && s->action == UOS_REL_PKG_APPLY && result != UOS_EAGAIN) { s->installed = true; }
            refresh(s);
            snprintf(s->status, sizeof(s->status), "%s", result ? failure(result) : "Complete");
        }
    } else if (key == '\t') {
        s->installed = !s->installed;
        refresh(s);
    } else if (key == 's' || key == '/') {
        s->searching = true;
    } else if (key == UOS_KEY_UP && s->selected) {
        --s->selected;
    } else if (key == UOS_KEY_DOWN && s->selected + 1 < s->count) {
        ++s->selected;
    } else if (key == '\n' || key == '\r') {
        select_action(s, s->installed ? UOS_REL_PKG_INSTALLED : UOS_REL_PKG_APPLY);
    } else if (s->installed && key == 'r') {
        select_action(s, UOS_REL_PKG_REMOVE);
    } else if (s->installed && key == 'b') {
        select_action(s, UOS_REL_PKG_ROLLBACK);
    }
}

int app_main(void)
{
    struct gui_client gui;
    struct software s = {0};
    if (!gui_open(&gui, "Software")) { return 1; }
    refresh(&s);
    bool ok = true;
    while ((ok = show(&gui, &s))) {
        struct canvas_input event;
        while (!gui_next(&gui, &event, 100)) {}
        if (event.kind != CANVAS_KEY) { continue; }
        if (event.key == CANVAS_CLOSE || (event.key == 'q' && !s.searching)) { break; }
        operate(&s, event.key);
    }
    gui_close(&gui);
    return ok ? 0 : 1;
}
