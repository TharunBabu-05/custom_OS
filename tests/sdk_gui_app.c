/* Standalone OurGUI application built strictly from the extracted OurOS SDK. */
#include "user.h"
#include "libc.h"
#include "sdk_caps.h"
#include "gui_client.h"

static void draw_state(struct gui_client *client, const char *title, const char *line)
{
    memset(client->pixels, 0, GUI_BYTES);
    gui_text_scaled(client->pixels, 1, 0, title, 0xffff, 8);
    gui_text_scaled(client->pixels, 1, 10, line, 0x9dff, 8);
    gui_text_scaled(client->pixels, 1, 24, "O:Open  Q:Quit", 0xffe0, 8);
    (void)gui_present(client, (struct ui_rect){0, 0, GUI_WIDTH, GUI_HEIGHT});
}

static void show_file(struct gui_client *client, const char *path)
{
    char preview[64] = "(unreadable)";
    int64_t fd = uos_open(path, UOS_READ);
    if (fd >= 0) {
        int64_t n = uos_read((uint64_t)fd, preview, sizeof(preview) - 1);
        (void)uos_close((uint64_t)fd);
        if (n >= 0) {
            preview[n] = 0;
            for (int64_t i = 0; i < n; ++i) {
                if (preview[i] == '\n' || preview[i] == '\r') {
                    preview[i] = 0;
                    break;
                }
            }
        }
    }
    const char *leaf = strrchr(path, '/');
    leaf = leaf ? leaf + 1 : path;
    uos_puts("sdkgui: opened ");
    uos_puts(path);
    uos_puts("\n");
    draw_state(client, leaf, preview);
}

int app_main(void)
{
    struct sdk_abi_info abi;
    (void)uos_abi_query(&abi);
    if (!sdk_abi_has(&abi, "gui") || !sdk_abi_has(&abi, "canvas")) {
        uos_puts("sdkgui: missing gui or canvas capability\n");
        return 2;
    }

    struct gui_client client;
    if (!gui_open(&client, "NotePad")) {
        uos_puts("sdkgui: compositor unavailable\n");
        return 1;
    }
    uos_puts("sdkgui: window displayed\n");

    char path[256] = "";
    if (uos_argc() >= 2 && uos_arg(1, path, sizeof(path)) > 0 && path[0]) {
        show_file(&client, path);
    } else {
        draw_state(&client, "NotePad", "No file selected");
    }

    for (;;) {
        struct canvas_input event;
        if (!gui_next(&client, &event, 200)) { continue; }
        if (event.kind != CANVAS_KEY) { continue; }
        if (event.key == 'q' || event.key == 'Q' || event.key == 27 || event.key == CANVAS_CLOSE) { break; }
        if (event.key == 'o' || event.key == 'O') {
            char chosen[256] = "";
            if (gui_file_dialog(&client, false, chosen)) {
                show_file(&client, chosen);
            } else {
                draw_state(&client, "NotePad", path[0] ? path : "No file selected");
            }
        }
    }

    gui_close(&client);
    uos_puts("sdkgui: clean exit\n");
    return 0;
}
