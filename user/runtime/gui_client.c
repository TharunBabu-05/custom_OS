#include "gui_client.h"
#include "libc.h"
#include "desktop_clipboard.h"

static bool send(const struct gui_client *client, const struct gui_message *message, int file)
{
    struct uos_local_message packet = {
        .data = (uintptr_t)message,
        .bytes = sizeof(*message),
        .fd = file,
        .rights = file < 0 ? 0 : UOS_READ,
        .name = GUI_SERVER};
    return uos_sendmsg((unsigned)client->socket, &packet) == sizeof(*message);
}
static bool receive(const struct gui_client *client, struct gui_message *message, unsigned ms)
{
    struct uos_poll_fd ready = {.fd = client->socket, .events = UOS_EVENT_READ};
    if (uos_poll(&ready, 1, ms) <= 0) { return false; }
    struct uos_local_message packet = {.data = (uintptr_t)message, .bytes = sizeof(*message), .fd = -1};
    int64_t bytes = uos_recvmsg((unsigned)client->socket, &packet);
    if (packet.fd >= 0) { (void)uos_nfd_close((unsigned)packet.fd); }
    return bytes == sizeof(*message) && !packet.flags && packet.fd < 0 && !strcmp(packet.name, GUI_SERVER) &&
        message->version == GUI_VERSION;
}
static void queue_input(struct gui_client *client, struct canvas_input event)
{
    unsigned capacity = sizeof(client->events) / sizeof(*client->events);
    if (client->event_count && event.kind == CANVAS_POINTER) {
        unsigned last = (client->event_head + client->event_count - 1) % capacity;
        const struct canvas_input previous = client->events[last];
        if (previous.kind == CANVAS_POINTER && previous.buttons == event.buttons) {
            client->events[last] = event;
            return;
        }
    }
    if (client->event_count == capacity) {
        client->event_head = (client->event_head + 1) % capacity;
        --client->event_count;
    }
    client->events[(client->event_head + client->event_count++) % capacity] = event;
}
static bool accepted(struct gui_client *client, unsigned operation, char *text, unsigned *mime)
{
    int64_t end = uos_time_ms() + 1500;
    do {
        struct gui_message reply;
        if (!receive(client, &reply, 100)) { continue; }
        if (reply.op == GUI_INPUT) {
            queue_input(client, reply.event);
            continue;
        }
        if (reply.op == GUI_REPLY && (unsigned)reply.x == operation) {
            if (text && !reply.status) {
                const char *end = memchr(reply.text, 0, sizeof(reply.text));
                unsigned type = reply.w ? (unsigned)reply.w : CLIP_TEXT_UTF8;
                if (!end || (mime && !clip_valid(type, reply.text, (size_t)(end - reply.text)))) { return false; }
                if (mime) { *mime = type; }
                memcpy(text, reply.text, sizeof(reply.text));
            }
            return reply.status == 0;
        }
    } while (uos_time_ms() < end);
    return false;
}
bool gui_open(struct gui_client *client, const char *title)
{
    *client = (struct gui_client){.socket = -1, .file = -1};
    unsigned long long pid = (unsigned long long)uos_getpid();
    char endpoint[40];
    snprintf(endpoint, sizeof(endpoint), "ourgui.%llu", pid);
    char path[48];
    snprintf(path, sizeof(path), "/tmp/gui.%llu", pid);
    int64_t socket = uos_socket(UOS_AF_UNIX, UOS_SOCK_DGRAM, 0);
    if (socket < 0) { return false; }
    client->socket = (int)socket;
    if (uos_bind((unsigned)socket, endpoint)) { goto fail; }
    int64_t file = uos_nfd_open(path, UOS_READ | UOS_WRITE | UOS_CREATE | UOS_EXCL | UOS_CLOEXEC);
    if (file < 0) { goto fail; }
    (void)strlcpy(client->path, path, sizeof(client->path));
    client->file = (int)file;
    const unsigned char blank[512] = {0};
    for (unsigned offset = 0; offset < GUI_BYTES; offset += sizeof(blank)) {
        if (uos_nfd_write((unsigned)file, blank, sizeof(blank)) != sizeof(blank)) { goto fail; }
    }
    int64_t pixels = uos_mmap_fd(NULL, GUI_BYTES, UOS_READ | UOS_WRITE, UOS_MAP_SHARED, (unsigned)file, 0);
    if (pixels <= 0) { goto fail; }
    client->pixels = (void *)(uintptr_t)pixels;
    struct gui_message request = {.version = GUI_VERSION, .op = GUI_OPEN};
    snprintf(request.text, sizeof(request.text), "%s", title);
    if (send(client, &request, (int)file) && accepted(client, GUI_OPEN, NULL, NULL)) { return true; }
fail:
    gui_close(client);
    return false;
}
bool gui_present(struct gui_client *client, struct ui_rect damage)
{
    const struct gui_message request = {
        .version = GUI_VERSION, .op = GUI_PRESENT, .x = damage.x, .y = damage.y, .w = damage.w, .h = damage.h};
    return send(client, &request, -1) && accepted(client, GUI_PRESENT, NULL, NULL);
}
bool gui_next(struct gui_client *client, struct canvas_input *event, unsigned ms)
{
    if (client->event_count) {
        *event = client->events[client->event_head];
        client->event_head = (client->event_head + 1) % (sizeof(client->events) / sizeof(*client->events));
        --client->event_count;
        return true;
    }
    struct gui_message message;
    bool input = receive(client, &message, ms) && message.op == GUI_INPUT;
    int64_t now = uos_time_ms();
    if (now >= client->next_ping) {
        const struct gui_message ping = {.version = GUI_VERSION, .op = GUI_PING};
        struct uos_local_message packet = {
            .data = (uintptr_t)&ping, .bytes = sizeof(ping), .fd = -1, .name = GUI_SERVER};
        int64_t sent = uos_sendmsg((unsigned)client->socket, &packet);
        client->next_ping = now + 1000;
        if (sent == UOS_ENOENT) {
            *event = (struct canvas_input){.kind = CANVAS_KEY, .key = CANVAS_CLOSE};
            return true;
        }
    }
    if (input) { *event = message.event; }
    return input;
}
bool gui_clipboard_typed(struct gui_client *client, char text[GUI_CLIPBOARD_BYTES], unsigned *mime, bool copy)
{
    size_t length = 0;
    if (copy) {
        while (length < GUI_CLIPBOARD_BYTES && text[length]) { ++length; }
    }
    if (length >= GUI_CLIPBOARD_BYTES || (copy && !clip_valid(*mime, text, length))) { return false; }
    unsigned char raw[GUI_CLIPBOARD_BYTES + 1] = {
        copy ? CLIP_SET_TYPED : CLIP_GET_TYPED, copy ? (unsigned char)*mime : 0};
    if (copy) { memcpy(raw + 2, text, length); }
    struct uos_local_message msg = {
        .data = (uintptr_t)raw, .bytes = (unsigned)(copy ? length + 2 : 1), .fd = -1, .name = CLIP_NAME};
    int64_t sent = uos_sendmsg((unsigned)client->socket, &msg);
    if (sent == UOS_ENOENT) {
        /* Standalone compositor tests use a private, headless clipboard. */
        struct gui_message request = {
            .version = GUI_VERSION, .op = copy ? GUI_CLIPBOARD_SET : GUI_CLIPBOARD_GET, .w = copy ? (int)*mime : 0};
        if (copy) { memcpy(request.text, text, length + 1); }
        return send(client, &request, -1) && accepted(client, request.op, copy ? NULL : text, copy ? NULL : mime);
    }
    if (sent != msg.bytes) { return false; }
    int64_t deadline = uos_time_ms() + 1000;
    while (uos_time_ms() < deadline) {
        struct uos_poll_fd poll = {.fd = client->socket, .events = UOS_EVENT_READ};
        if (uos_poll(&poll, 1, 100) <= 0) { continue; }
        union {
            struct clip_reply clip;
            struct gui_message gui;
        } response;
        msg = (struct uos_local_message){.data = (uintptr_t)&response, .bytes = sizeof(response), .fd = -1};
        int64_t n = uos_recvmsg((unsigned)client->socket, &msg);
        bool ok = n == sizeof(response.clip) && !msg.flags && !strcmp(msg.name, CLIP_NAME) && !response.clip.status;
        if (ok && !copy) {
            length = response.clip.bytes;
            ok = length < GUI_CLIPBOARD_BYTES &&
                ((!length && (!response.clip.mime || response.clip.mime == CLIP_TEXT_UTF8)) ||
                 (msg.fd >= 0 && uos_nfd_read((unsigned)msg.fd, text, length) == (int64_t)length &&
                  clip_valid(response.clip.mime, text, length)));
            if (ok) {
                text[length] = 0;
                *mime = response.clip.mime;
            }
        }
        if (msg.fd >= 0) { (void)uos_nfd_close((unsigned)msg.fd); }
        if (n == sizeof(response.gui) && !msg.flags && !strcmp(msg.name, GUI_SERVER) &&
            response.gui.version == GUI_VERSION && response.gui.op == GUI_INPUT) {
            queue_input(client, response.gui.event);
            continue;
        }
        if (n == sizeof(response.clip) && !strcmp(msg.name, CLIP_NAME)) { return ok; }
    }
    return false;
}
bool gui_clipboard(struct gui_client *client, char text[GUI_CLIPBOARD_BYTES], bool copy)
{
    unsigned mime = CLIP_TEXT_UTF8;
    return gui_clipboard_typed(client, text, &mime, copy) && (copy || !mime || mime == CLIP_TEXT_UTF8);
}
void gui_close(struct gui_client *client)
{
    if (client->socket >= 0) {
        const struct gui_message request = {.version = GUI_VERSION, .op = GUI_CLOSE};
        if (send(client, &request, -1)) { (void)accepted(client, GUI_CLOSE, NULL, NULL); }
        (void)uos_nfd_close((unsigned)client->socket);
    }
    if (client->pixels) { (void)uos_munmap(client->pixels, GUI_BYTES); }
    if (client->file >= 0) { (void)uos_nfd_close((unsigned)client->file); }
    if (*client->path) { (void)uos_remove(client->path, 0); }
    *client = (struct gui_client){.socket = -1, .file = -1};
}
void gui_text_span(uint16_t *pixels, unsigned x, unsigned y, const unsigned char *text, size_t length, uint16_t ink)
{
    for (size_t at = 0; at < length && x <= GUI_WIDTH - 8 && y <= GUI_HEIGHT - 8; x += 8) {
        size_t next = utf8_next(text, length, at);
        uint8_t glyph[8];
        ui_utf8_glyph(text + at, next - at, glyph);
        for (unsigned row = 0; row < 8; ++row) {
            for (unsigned col = 0; col < 8; ++col) {
                if (glyph[row] & (1u << col)) { pixels[(y + row) * GUI_WIDTH + x + col] = ink; }
            }
        }
        at = next;
    }
}
void gui_text(uint16_t *pixels, unsigned x, unsigned y, const char *text, uint16_t ink)
{ gui_text_span(pixels, x, y, (const unsigned char *)text, strlen(text), ink); }

void gui_text_scaled(uint16_t *pixels, unsigned x, unsigned y, const char *text, uint16_t ink, unsigned height)
{ ui_text565(pixels, GUI_WIDTH, GUI_HEIGHT, GUI_WIDTH, x, y, text, ink, height); }

bool gui_file_dialog(struct gui_client *client, bool save, char path[256])
{
    char directory[256] = "/data", name[256] = "";
    unsigned index = 0, buttons = 0, focus = 0;
    if (save && *path) {
        const char *slash = strrchr(path, '/');
        size_t prefix = slash ? (size_t)(slash - path) : 0;
        if (slash) {
            if (prefix) {
                memcpy(directory, path, prefix);
                directory[prefix] = 0;
            } else {
                memcpy(directory, "/", 2);
            }
        } else if (uos_getcwd(directory, sizeof(directory)) < 0) {
            return false;
        }
        (void)strlcpy(name, slash ? slash + 1 : path, sizeof(name));
    }
    for (;;) {
        struct uos_entry entry = {0};
        bool listed = uos_readdir(directory, index, &entry) == 1;
        memset(client->pixels, 0, GUI_BYTES);
        gui_text_scaled(client->pixels, 1, 0, save ? "Save file" : "Open file", 0xffff, 8);
        gui_text_scaled(client->pixels, 1, 8, directory, 0x9dff, 8);
        gui_text_scaled(client->pixels, 1, 16, *name ? name : listed ? entry.name : "(empty)", 0xffff, 8);
        gui_text_scaled(client->pixels, 1, 24, "<  >   OK X", 0xffe0, 8);
        static const struct ui_rect targets[] = {{0, 16, 64, 8}, {35, 24, 17, 8}, {52, 24, 12, 8}};
        struct ui_rect focused = targets[focus];
        for (int x = focused.x; x < focused.x + focused.w; ++x) {
            client->pixels[(focused.y + 7) * GUI_WIDTH + x] = 0xffe0;
        }
        if (!gui_present(client, (struct ui_rect){0, 0, GUI_WIDTH, GUI_HEIGHT})) { return false; }
        for (;;) {
            struct canvas_input event;
            if (!gui_next(client, &event, 250)) { continue; }
            int key = event.key;
            if (event.kind == CANVAS_POINTER) {
                bool pushed = (event.buttons & 1) && !(buttons & 1);
                buttons = event.buttons;
                if (!pushed) { continue; }
                if (event.y >= 24) {
                    key = event.x < 12 ? UOS_KEY_UP : event.x < 25 ? UOS_KEY_DOWN : event.x < 52 ? '\n' : 27;
                } else if (event.y >= 16) {
                    key = '\n';
                } else {
                    continue;
                }
            } else if (event.kind != CANVAS_KEY) {
                continue;
            }
            if (key == 27 || (event.kind == CANVAS_KEY && key == CANVAS_CLOSE)) { return false; }
            if (key == '\t') {
                focus = (focus + 1) % 3;
                break;
            }
            if ((key == '\n' || key == '\r') && focus == 2 && event.kind == CANVAS_KEY) { return false; }
            if (key == UOS_KEY_UP || key == UOS_KEY_DOWN) {
                focus = 0;
                if (key == UOS_KEY_UP && index) { --index; }
                if (key == UOS_KEY_DOWN && listed) {
                    struct uos_entry next;
                    if (uos_readdir(directory, index + 1, &next) == 1) { ++index; }
                }
                name[0] = 0;
            } else if (key == UOS_KEY_LEFT) {
                char *slash = strrchr(directory, '/');
                slash[slash == directory ? 1 : 0] = 0;
                index = 0;
                name[0] = 0;
            } else if (key == '\n' || key == '\r' || key == UOS_KEY_RIGHT) {
                char selected[256];
                const char *leaf = *name ? name : listed ? entry.name : "";
                if (!*leaf || !strcmp(leaf, ".") || !strcmp(leaf, "..") || strchr(leaf, '/')) { continue; }
                int length = snprintf(selected, sizeof(selected), "%s%s%s", directory, directory[1] ? "/" : "", leaf);
                if (length < 0 || (size_t)length >= sizeof(selected)) { continue; }
                if (!*name && entry.type == UOS_DIRECTORY) {
                    (void)strlcpy(directory, selected, sizeof(directory));
                    index = 0;
                } else if (key != UOS_KEY_RIGHT) {
                    struct uos_entry chosen;
                    if (!save && (uos_stat(selected, &chosen) || chosen.type != UOS_FILE)) { continue; }
                    (void)strlcpy(path, selected, 256);
                    return true;
                }
            } else if (save) {
                size_t size = strlen(name);
                if ((key == 8 || key == 127) && size) {
                    name[size - 1] = 0;
                } else if (key >= 32 && key <= 126 && key != '/' && size + 1 < sizeof(name)) {
                    name[size] = (char)key;
                    name[size + 1] = 0;
                }
            }
            break;
        }
    }
}
