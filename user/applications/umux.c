#include "native_dev.h"
#include <stdlib.h>
#include <string.h>

enum { WIDTH = 76, HISTORY = 64, VIEW = 12, TOKEN = 32 };
enum { UPDATE, INPUT, HORIZONTAL, VERTICAL, FOCUS, OLDER, NEWER, SEARCH, STOP };
struct request {
    uint8_t op, value;
    char text[46];
};
struct view {
    uint32_t revision;
    uint8_t panes, focus, vertical, scrolled, found;
    char lines[2][VIEW][WIDTH + 1];
};
struct pane {
    int fd;
    int64_t pid;
    unsigned row, column, lines, escape;
    char history[HISTORY][WIDTH + 1];
};
struct session {
    struct pane pane[2];
    unsigned panes, focus, vertical, offset, revision, found;
};

static bool transfer(int fd, void *buffer, size_t bytes, bool sending)
{
    unsigned char *at = buffer;
    int64_t until = uos_time_ms() + 1500;
    while (bytes) {
        size_t chunk = bytes > 512 ? 512 : bytes;
        int64_t n = sending ? uos_nfd_write((unsigned)fd, at, chunk) : uos_nfd_read((unsigned)fd, at, chunk);
        if (n == UOS_EAGAIN) {
            if (uos_time_ms() >= until) { return false; }
            struct uos_poll_fd event = {.fd = fd, .events = sending ? UOS_EVENT_WRITE : UOS_EVENT_READ};
            if (uos_poll(&event, 1, 50) < 0) { return false; }
            continue;
        }
        if (n <= 0 || (uint64_t)n > chunk) { return false; }
        at += n;
        bytes -= (size_t)n;
    }
    return true;
}

static bool pane_start(struct pane *p)
{
    int fds[2];
    if (uos_pty(fds, UOS_CLOEXEC)) { return false; }
    if (uos_ioctl((unsigned)fds[0], UOS_IOCTL_TTY_SET_MODE, NULL, 0)) {
        (void)uos_nfd_close((unsigned)fds[0]);
        (void)uos_nfd_close((unsigned)fds[1]);
        return false;
    }
    int64_t child = uos_fork();
    if (!child) {
        struct app_args args = {0};
        bool good = dev_args_add(&args, "/boot/SHELL.ELF") && dev_args_add(&args, "--stream");
        for (unsigned i = 0; i < 3 && good; ++i) { good = uos_nfd_dup2((unsigned)fds[1], i, 0) == i; }
        if (good) { (void)uos_exec(&args); }
        (void)uos_call2(UOS_SYS_EXIT, 126, 0);
        for (;;) { (void)uos_yield(); }
    }
    (void)uos_nfd_close((unsigned)fds[1]);
    if (child < 0) {
        (void)uos_nfd_close((unsigned)fds[0]);
        return false;
    }
    p->pid = child;
    p->fd = fds[0];
    p->lines = 1;
    return true;
}

static void advance(struct pane *p)
{
    p->row = (p->row + 1) % HISTORY;
    p->column = 0;
    if (p->lines < HISTORY) { ++p->lines; }
    memset(p->history[p->row], 0, WIDTH + 1);
}

static void record(struct pane *p, unsigned char byte)
{
    if (p->escape) {
        if (p->escape == 1) {
            p->escape = byte == '[' ? 2 : 0;
        } else if (byte >= 0x40 && byte <= 0x7e) {
            p->escape = 0;
        }
        return;
    }
    if (byte == 27) {
        p->escape = 1;
        return;
    }
    if (byte == '\r') {
        p->column = 0;
        return;
    }
    if (byte == '\n') {
        advance(p);
        return;
    }
    if (byte == 8 || byte == 127) {
        if (p->column) { --p->column; }
        return;
    }
    if (byte < ' ' || byte > '~') { return; }
    if (p->column == WIDTH) { advance(p); }
    p->history[p->row][p->column++] = (char)byte;
}

static void drain(struct session *s)
{
    char bytes[256];
    for (unsigned i = 0; i < s->panes; ++i) {
        struct pane *p = &s->pane[i];
        if (p->fd < 0) { continue; }
        for (unsigned batch = 0; batch < 4; ++batch) {
            int64_t n = uos_nfd_read((unsigned)p->fd, bytes, sizeof(bytes));
            if (n == UOS_EAGAIN) { break; }
            if (n <= 0) {
                (void)uos_nfd_close((unsigned)p->fd);
                p->fd = -1;
                struct uos_child_info info;
                if (!uos_child_poll((uint64_t)p->pid, &info) && info.finished) {
                    (void)uos_wait((uint64_t)p->pid);
                    p->pid = 0;
                }
                advance(p);
                memcpy(p->history[p->row], "[pane closed]", sizeof("[pane closed]"));
                ++s->revision;
                break;
            }
            for (int64_t j = 0; j < n; ++j) { record(p, (unsigned char)bytes[j]); }
            ++s->revision;
        }
    }
}

static void split(struct session *s, bool vertical)
{
    if (s->panes == 1 && pane_start(&s->pane[1])) { s->panes = 2; }
    if (s->panes != 2) { return; }
    s->vertical = vertical;
    struct uos_tty_size size = {vertical ? 38u : WIDTH, vertical ? VIEW : VIEW / 2};
    for (unsigned i = 0; i < 2; ++i) {
        if (s->pane[i].fd >= 0) { (void)uos_ioctl((unsigned)s->pane[i].fd, UOS_IOCTL_PTY_RESIZE, &size, sizeof(size)); }
    }
}

static void operate(struct session *s, struct request *r)
{
    struct pane *focus = &s->pane[s->focus];
    if (r->op == UPDATE) { return; }
    ++s->revision;
    switch (r->op) {
        case INPUT:
            if (focus->fd >= 0) { (void)transfer(focus->fd, &r->value, 1, true); }
            s->offset = s->found = 0;
            break;
        case HORIZONTAL:
        case VERTICAL: split(s, r->op == VERTICAL); break;
        case FOCUS:
            if (r->value < s->panes) {
                s->focus = r->value;
                s->offset = s->found = 0;
            }
            break;
        case OLDER:
            if (s->offset + 1 < focus->lines) { ++s->offset; }
            break;
        case NEWER:
            if (s->offset) { --s->offset; }
            break;
        case SEARCH:
            s->found = 0;
            r->text[sizeof(r->text) - 1] = 0;
            for (unsigned i = 0; r->text[0] && i < focus->lines; ++i) {
                if (strstr(focus->history[(focus->row + HISTORY - i) % HISTORY], r->text)) {
                    s->offset = i;
                    s->found = 1;
                    break;
                }
            }
            break;
    }
}

static void snapshot(const struct session *s, struct view *v)
{
    *v = (struct view){
        .revision = s->revision,
        .panes = (uint8_t)s->panes,
        .focus = (uint8_t)s->focus,
        .vertical = (uint8_t)s->vertical,
        .scrolled = (uint8_t)s->offset,
        .found = (uint8_t)s->found};
    for (unsigned i = 0; i < s->panes; ++i) {
        const struct pane *p = &s->pane[i];
        unsigned offset = i == s->focus ? s->offset : 0;
        unsigned height = s->panes == 2 && !s->vertical ? VIEW / 2 : VIEW;
        for (unsigned j = 0; j < height && offset + j < p->lines; ++j) {
            memcpy(v->lines[i][height - 1 - j], p->history[(p->row + HISTORY - offset - j) % HISTORY], WIDTH + 1);
        }
    }
}

static int serve(void)
{
    const char hex[] = "0123456789abcdef";
    unsigned char random[TOKEN / 2];
    char name[4 + TOKEN + 1] = "mux-";
    if (uos_random(random, sizeof(random))) {
        uos_puts("umux: session tokens require a random source\n");
        return 1;
    }
    for (unsigned i = 0; i < sizeof(random); ++i) {
        name[4 + i * 2] = hex[random[i] >> 4];
        name[5 + i * 2] = hex[random[i] & 15];
    }
    struct session *s = calloc(1, sizeof(*s));
    int listener = (int)uos_socket(UOS_AF_UNIX, UOS_SOCK_STREAM, UOS_CLOEXEC);
    if (!s || listener < 0 || uos_bind((unsigned)listener, name) || uos_listen((unsigned)listener, 1) ||
        !pane_start(&s->pane[0])) {
        if (listener >= 0) { (void)uos_nfd_close((unsigned)listener); }
        free(s);
        uos_puts("umux: could not start session\n");
        return 1;
    }
    s->panes = 1;
    printf("umux: attach with umux attach %s\n", name + 4);
    int client = -1;
    bool stop = false;
    while (!stop) {
        drain(s);
        if (client < 0) { client = (int)uos_accept((unsigned)listener); }
        struct uos_poll_fd events[3] = {
            {.fd = client < 0 ? listener : client, .events = UOS_EVENT_READ},
            {.fd = s->pane[0].fd, .events = UOS_EVENT_READ},
            {.fd = s->panes == 2 ? s->pane[1].fd : -1, .events = UOS_EVENT_READ}};
        if (uos_poll(events, 3, 100) < 0) { break; }
        if (client < 0 || !events[0].revents) { continue; }
        struct request r;
        struct view v;
        if (transfer(client, &r, sizeof(r), false)) {
            if (r.op == STOP) {
                stop = true;
                continue;
            }
            operate(s, &r);
            drain(s);
            snapshot(s, &v);
            if (transfer(client, &v, sizeof(v), true)) { continue; }
        }
        (void)uos_nfd_close((unsigned)client);
        client = -1;
    }
    if (client >= 0) { (void)uos_nfd_close((unsigned)client); }
    (void)uos_nfd_close((unsigned)listener);
    for (unsigned i = 0; i < s->panes; ++i) {
        if (s->pane[i].fd >= 0) { (void)uos_nfd_close((unsigned)s->pane[i].fd); }
        if (s->pane[i].pid > 0) {
            (void)uos_signal_send((uint64_t)s->pane[i].pid, UOS_SIGTERM);
            (void)uos_wait((uint64_t)s->pane[i].pid);
        }
    }
    free(s);
    uos_puts("umux: session closed\n");
    return 0;
}

static void label(unsigned row, unsigned col, unsigned pane, bool active)
{ printf("\033[%u;%uH\033[7m %c pane %u \033[0m", row, col, active ? '*' : ' ', pane + 1); }

static void render(const struct view *v, unsigned columns)
{
    uos_puts("\033[2J");
    bool side = v->panes == 2 && v->vertical;
    unsigned width = side ? (columns - 1) / 2 : columns;
    if (width > WIDTH) { width = WIDTH; }
    for (unsigned i = 0; i < v->panes; ++i) {
        unsigned rows = v->panes == 2 && !side ? VIEW / 2 : VIEW;
        unsigned row = i && !side ? rows + 2 : 1, col = i && side ? width + 2 : 1;
        label(row, col, i, i == v->focus);
        for (unsigned j = 0; j < rows; ++j) {
            char text[WIDTH + 1];
            memcpy(text, v->lines[i][j], width);
            text[width] = 0;
            printf("\033[%u;%uH%s", row + j + 1, col, text);
        }
    }
    printf(
        "\033[%u;1H\033[7m umux  Ctrl+B: %% | \" | 1/2 | [/] | / | d | q  history=%u%s \033[0m\r\n", VIEW + 4,
        (unsigned)v->scrolled, v->found ? " match" : "");
}

static bool search(char *text, size_t size)
{
    uos_puts("\033[2J\033[HSearch scrollback:\r\n");
    size_t length = 0;
    for (;;) {
        int64_t key = uos_readkey(1000);
        if (key == UOS_ETIMEDOUT || key == UOS_EAGAIN) { continue; }
        if (key < 0 || key == 27) { return false; }
        if (key == '\r' || key == '\n') {
            text[length] = 0;
            return length != 0;
        }
        if ((key == 8 || key == 127) && length) {
            --length;
            uos_puts("\b \b");
        } else if (key >= ' ' && key < '\x7f' && length + 1 < size) {
            text[length++] = (char)key;
            char echo[2] = {(char)key, 0};
            uos_puts(echo);
        }
    }
}

static int attach(const char *token)
{
    if (strlen(token) != TOKEN || strspn(token, "0123456789abcdef") != TOKEN) { return 2; }
    char name[4 + TOKEN + 1] = "mux-";
    memcpy(name + 4, token, TOKEN + 1);
    int fd = (int)uos_socket(UOS_AF_UNIX, UOS_SOCK_STREAM, UOS_CLOEXEC);
    int64_t mode = uos_terminal_mode();
    int64_t connected = fd < 0 ? fd : uos_connect((unsigned)fd, name);
    int64_t raw = mode;
    for (unsigned attempt = 0; connected == 0 && mode >= 0; ++attempt) {
        raw = uos_terminal_set_mode(0);
        if (raw != UOS_ENOTTY || attempt == 20 || uos_sleep_ms(10)) { break; }
    }
    if (connected || mode < 0 || raw) {
        if (fd >= 0) { (void)uos_nfd_close((unsigned)fd); }
        printf(
            "umux: attach failed (socket=%lld terminal=%lld)\n", (long long)connected,
            (long long)(mode < 0 ? mode : raw));
        return 1;
    }
    struct uos_terminal_info term;
    unsigned cols = uos_terminal_info(&term) || term.columns < 24 ? 80 : term.columns;
    struct request r = {0};
    struct view v;
    uint32_t seen = UINT32_MAX;
    bool detach = false, stop = false;
    uos_puts("\033[?25l\033[?1000;1006h");
    for (;;) {
        if (!transfer(fd, &r, sizeof(r), true)) { break; }
        if (r.op == STOP) {
            stop = true;
            break;
        }
        if (!transfer(fd, &v, sizeof(v), false) || (v.panes != 1 && v.panes != 2) || v.focus >= v.panes) { break; }
        if (seen != v.revision) {
            render(&v, cols);
            seen = v.revision;
        }
        r = (struct request){0};
        int64_t key = uos_readkey(100);
        if (key == UOS_EAGAIN || key == UOS_ETIMEDOUT) { continue; }
        if (key < 0) { break; }
        if (key & UOS_KEY_POINTER) {
            if (v.panes == 2 && !(key & UOS_POINTER_RELEASE) && !((key >> UOS_POINTER_BUTTON_SHIFT) & 3)) {
                unsigned x = (unsigned)key & UOS_POINTER_COORD_MASK;
                unsigned y = (unsigned)(key >> UOS_POINTER_ROW_SHIFT) & UOS_POINTER_COORD_MASK;
                unsigned width = (cols - 1) / 2;
                if (width > WIDTH) { width = WIDTH; }
                if (y <= (v.vertical ? VIEW + 1 : VIEW + 2)) {
                    r.op = FOCUS;
                    r.value = (uint8_t)(v.vertical ? x > width + 1 : y >= VIEW / 2 + 2);
                }
            }
            continue;
        }
        if (key != 2) {
            r.op = INPUT;
            r.value = (uint8_t)key;
            continue;
        }
        switch (uos_readkey(1000)) {
            case 'd': detach = true; break;
            case 'q': r.op = STOP; break;
            case '%': r.op = VERTICAL; break;
            case '"': r.op = HORIZONTAL; break;
            case '1': r.op = FOCUS; break;
            case '2':
                r.op = FOCUS;
                r.value = 1;
                break;
            case '[': r.op = OLDER; break;
            case ']': r.op = NEWER; break;
            case '/':
                if (search(r.text, sizeof(r.text))) { r.op = SEARCH; }
                seen = UINT32_MAX;
                break;
            default: break;
        }
        if (detach) { break; }
    }
    (void)uos_terminal_set_mode((unsigned)mode);
    (void)uos_nfd_close((unsigned)fd);
    uos_puts("\033[?1000;1006l\033[2J\033[H\033[?25h");
    uos_puts(stop ? "umux: stop requested\n" : detach ? "umux: detached\n" : "umux: connection ended\n");
    return stop || detach ? 0 : 1;
}

int app_main(void)
{
    char command[12], token[TOKEN + 1];
    int64_t argc = uos_argc();
    if (argc == 2 && uos_arg(1, command, sizeof(command)) > 0 && !strcmp(command, "serve")) { return serve(); }
    if (argc == 3 && uos_arg(1, command, sizeof(command)) > 0 && !strcmp(command, "attach") &&
        uos_arg(2, token, sizeof(token)) == TOKEN) {
        return attach(token);
    }
    uos_puts("Usage: bg 300 umux serve | umux attach TOKEN\n");
    return 2;
}
