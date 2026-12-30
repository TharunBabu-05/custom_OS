#include "process_internal.h"

struct vt_input proc_vt_inputs[VT_COUNT];

_Static_assert(
    (int)CONSOLE_KEY_UP == (int)UOS_KEY_UP && (int)CONSOLE_KEY_DELETE == (int)UOS_KEY_DELETE, "terminal key ABI");

void proc_input_clear_on(unsigned vt) { proc_zero(&proc_vt_inputs[vt], sizeof(proc_vt_inputs[vt])); }

static void input_clear(void) { proc_input_clear_on(proc_virtual_focus); }

unsigned proc_terminal_owner_on(unsigned vt)
{
    if (!proc_interactive || vt >= proc_virtual_count || !proc_live(proc_task_at(vt))) { return SERVICE_SLOT_BASE; }
    unsigned owner = vt;
    while (owner < proc_total && proc_task_at(owner) && proc_task_at(owner)->status == CHILD_WAIT &&
           proc_task_at(owner)->numbered[0].kind == FD_INPUT && !proc_task_at(owner)->stdin_handle) {
        owner = proc_task_at(owner)->wait_child;
    }
    return owner;
}

unsigned proc_terminal_owner(void) { return proc_terminal_owner_on(proc_virtual_focus); }

bool proc_terminal_access(const struct process *p)
{
    if (!proc_interactive || p->vt >= proc_virtual_count || !proc_live(proc_task_at(p->vt)) || p->stdin_handle ||
        (proc_channel.proc_active && proc_channel.attached && proc_task_at(proc_channel.parent)->vt == p->vt)) {
        return false;
    }
    unsigned slot = proc_foreground_slot(p);
    /* A descendant may prepare a read early. Only the current terminal
     * owner consumes input, and redirected stdin ends the delegation. */
    if (slot < proc_total && proc_task_at(slot) == p) {
        if (slot == p->vt) { return true; }
        slot = p->parent;
        while (slot < proc_total && proc_task_at(slot) && proc_task_at(slot)->numbered[0].kind == FD_INPUT &&
               !proc_task_at(slot)->stdin_handle) {
            if (slot == p->vt) { return true; }
            slot = proc_task_at(slot)->parent;
        }
    }
    return false;
}

bool proc_terminal_can_read(const struct process *p)
{ return p->numbered[0].kind == FD_INPUT && proc_terminal_access(p); }

unsigned proc_tty_mode(const struct process *p) { return p->tty_flags_xor ^ UOS_TTY_DEFAULT; }

uint64_t process_pty(const struct process *p)
{
    if (!p || p->numbered[0].kind != FD_LOCAL) { return 0; }
    uint64_t token = p->numbered[0].token;
    return local_socket_pty_slave(token) ? token : 0;
}

bool process_tty_write(uint64_t owner)
{
    struct process *p = proc_task(owner, true);
    return !owner || process_pty(p) || (p && proc_interactive && proc_foreground_slot(p) < SERVICE_SLOT_BASE);
}

bool process_pty_size(uint64_t owner, unsigned *columns, unsigned *rows)
{
    uint64_t token = process_pty(proc_task(owner, true));
    struct uos_tty_size size;
    if (!token || local_socket_pty_ioctl(token, UOS_IOCTL_TTY_SIZE, &size)) { return false; }
    *columns = size.columns;
    *rows = size.rows;
    return true;
}

void proc_tty_output(const struct process *p, const unsigned char *data, size_t bytes)
{
    unsigned flags = p ? proc_tty_mode(p) : UOS_TTY_DEFAULT;
    bool raw = proc_interactive && !(flags & UOS_TTY_ICANON);
    for (size_t i = 0; i < bytes; ++i) {
        unsigned char ch = data[i];
        char c = (ch >= 32 && ch != 127) || ch == '\n' || ch == '\r' || ch == '\t' ||
                (raw && (ch == 27 || ch == 8 || ch == 7))
            ? (char)ch
            : '.';
        if (!p || p->vt == proc_virtual_focus) {
            console_terminal_putc(c, (flags & UOS_TTY_OPOST) != 0);
        } else {
            framebuffer_console_vt_putc(p->vt, c);
        }
    }
}

bool process_tty_output(uint64_t owner, const void *data, size_t bytes)
{
    struct process *p = proc_task(owner, true);
    uint64_t token = process_pty(p);
    if (token) {
        if (bytes > UOS_LOCAL_MSG_MAX) { return false; }
        return local_socket_send(token, &(struct local_packet){.data = data, .bytes = (unsigned)bytes}) ==
            (int64_t)bytes;
    }
    if (owner && (!p || !proc_interactive || proc_foreground_slot(p) >= SERVICE_SLOT_BASE)) { return false; }
    proc_tty_output(p, data, bytes);
    return true;
}

unsigned proc_tty_available(const struct process *p)
{
    if (proc_terminal_owner() != proc_foreground_slot(p)) { return 0; }
    if (!(proc_tty_mode(p) & UOS_TTY_ICANON)) { return input_count; }
    for (unsigned i = 0; i < input_count; ++i) {
        unsigned char ch = input_queue[(input_head + i) % TERMINAL_BYTES];
        if (ch == '\r' || ch == '\n') { return i + 1; }
    }
    return 0;
}

size_t proc_tty_dequeue(struct process *p, unsigned char *data, size_t bytes)
{
    unsigned available = proc_tty_available(p);
    if (bytes > available) { bytes = available; }
    for (size_t i = 0; i < bytes; ++i) {
        data[i] = input_queue[input_head];
        input_queue[input_head] = 0;
        input_head = (input_head + 1) % TERMINAL_BYTES;
        --input_count;
    }
    return bytes;
}

unsigned process_tty_ready(uint64_t owner)
{
    struct process *p = proc_task(owner, true);
    uint64_t token = process_pty(p);
    if (token) { return local_socket_ready(token); }
    if (!p || !proc_terminal_access(p)) { return process_tty_write(owner) ? UOS_EVENT_WRITE : UOS_EVENT_ERROR; }
    return UOS_EVENT_WRITE | (proc_tty_available(p) ? UOS_EVENT_READ : 0);
}

enum fs_result process_tty_read(uint64_t owner, void *data, size_t bytes, size_t *count)
{
    struct process *p = proc_task(owner, true);
    uint64_t token = process_pty(p);
    if (token) {
        int64_t n = local_socket_pty_read(token, data, bytes);
        if (n < 0) { return n == UOS_EAGAIN ? FS_AGAIN : FS_NOT_TTY; }
        *count = (size_t)n;
        return FS_OK;
    }
    if (!p || !proc_terminal_access(p)) { return FS_NOT_TTY; }
    p->tty_stream = true;
    *count = proc_tty_dequeue(p, data, bytes);
    return *count || !bytes ? FS_OK : FS_AGAIN;
}

/* Only input waits of the current terminal owner suspend a child deadline. */
void proc_terminal_deadlines(uint64_t now)
{
    for (unsigned i = 0; i < proc_total; ++i) {
        struct process *p = proc_task_at(i);
        if (!proc_live(p) || !p->terminal_idle) { continue; }
        bool waiting = i == proc_terminal_owner_on(p->vt) && p->status == INPUT_WAIT && !p->suspended_at;
        if (p->terminal_idle_since) {
            if (waiting) { continue; }
            p->deadline += now - p->terminal_idle_since;
            p->terminal_idle_since = 0;
        }
        if (waiting && (int64_t)(now - p->deadline) < 0) { p->terminal_idle_since = now; }
    }
}

int64_t proc_terminal_control(struct process *p, uint64_t action, uint64_t out)
{
    if (action == UOS_TERMINAL_PIPE_JOB) {
        if (out || !proc_channel.proc_active || !proc_channel.managed || proc_channel.parent != p->slot) {
            return UOS_ECHILD;
        }
        return (int64_t)proc_visible_pid(p, proc_task_at(proc_channel.slots[0]));
    }
    if (action == UOS_TERMINAL_CPU_TIME) {
        struct uos_cpu_time sample = {.elapsed = cpu_uptime_ticks(), .online = proc_cpu_online};
        /* The ABI record holds four CPUs; larger guests report the first four. */
        for (unsigned i = 0; i < RUN_QUEUE_CPUS && i < sizeof(sample.user) / sizeof(sample.user[0]); ++i) {
            sample.user[i] = proc_cpu_user_time[i];
        }
        if (!proc_user_range(p, out, sizeof(sample), true)) { return UOS_EFAULT; }
        proc_user_copy(p, out, &sample, sizeof(sample), true);
        return 0;
    }
    if (p->numbered[0].kind == FD_LOCAL && local_socket_pty_slave(p->numbered[0].token)) {
        uint64_t token = p->numbered[0].token;
        if (action == UOS_TERMINAL_GET_MODE) { return out ? UOS_ERROR : local_socket_pty_mode(token, 0, false); }
        if (action == UOS_TERMINAL_SET_MODE) {
            if (out > UOS_TTY_DEFAULT) { return UOS_ERROR; }
            p->pty_keys = (struct terminal_keys){0};
            return local_socket_pty_mode(token, (unsigned)out, true);
        }
        if (action == UOS_TERMINAL_CLEAR) {
            if (out || p->numbered[1].token != token || p->numbered[1].kind != FD_LOCAL) { return UOS_ENOTTY; }
            static const uint8_t clear[] = "\033[2J\033[H";
            int64_t n = local_socket_send(token, &(struct local_packet){.data = clear, .bytes = sizeof(clear) - 1});
            return n == (int64_t)sizeof(clear) - 1 ? 0 : n;
        }
        struct uos_tty_size size;
        if (action == UOS_TERMINAL_INFO && !local_socket_pty_ioctl(token, UOS_IOCTL_TTY_SIZE, &size)) {
            struct uos_terminal_info info = {size.columns, size.rows, UOS_TERMINAL_PTY, 0};
            if (!proc_user_range(p, out, sizeof(info), true)) { return UOS_EFAULT; }
            proc_user_copy(p, out, &info, sizeof(info), true);
            return 0;
        }
    }
    if (!proc_terminal_can_read(p)) { return UOS_ENOTTY; }
    if (action == UOS_TERMINAL_GET_MODE) { return out ? UOS_ERROR : (int64_t)proc_tty_mode(p); }
    if (action == UOS_TERMINAL_SET_MODE) {
        if (out > UOS_TTY_DEFAULT) { return UOS_ERROR; }
        if (proc_current != proc_terminal_owner_on(p->vt)) { return UOS_ENOTTY; }
        p->tty_flags_xor = (unsigned)out ^ UOS_TTY_DEFAULT;
        proc_vt_inputs[p->vt].keys = (struct terminal_keys){0};
        return 0;
    }
    if (action == UOS_TERMINAL_CLEAR) {
        if (out) { return UOS_ERROR; }
        if (proc_current != proc_terminal_owner_on(p->vt) || p->numbered[1].kind != FD_OUTPUT || p->stdout_handle) {
            return UOS_ENOTTY;
        }
        if (p->vt == proc_virtual_focus) {
            framebuffer_console_clear_outputs();
        } else {
            framebuffer_console_vt_clear(p->vt);
        }
        return 0;
    }
    if (action != UOS_TERMINAL_INFO) { return UOS_ERROR; }
    if (!proc_user_range(p, out, sizeof(struct uos_terminal_info), true)) { return UOS_EFAULT; }
    unsigned columns = 80, rows = 24;
    bool mirrored = framebuffer_console_size(&columns, &rows);
    struct uos_terminal_info info = {
        columns, rows,
        (mirrored ? UOS_TERMINAL_FRAMEBUFFER : 0) |
            (p->stdout_handle || p->numbered[1].kind == FD_FILE ? UOS_TERMINAL_OUTPUT_FILE : 0),
        0};
    proc_user_copy(p, out, &info, sizeof(info), true);
    return 0;
}

static void terminal_cancel(struct process *p, int code)
{
    proc_stop_process(p, CANCELLED, code, code == 130 ? UOS_SIGINT : 0);
    input_clear();
    console_write(code == 130 ? "^C\n" : "\nTerminal queue overflow; application cancelled.\n");
}

static void terminal_interrupt(struct process *p)
{
    if (!proc_budget_seconds && p == proc_task_at(proc_virtual_focus) && !p->execs && p->status == INPUT_WAIT &&
        proc_user_range(p, p->input_address, 1, true)) {
        char empty = '\0';
        proc_user_copy(p, p->input_address, &empty, 1, true);
        ARCH_SYSCALL_RESULT(&p->context) = 0;
        p->input_address = 0;
        proc_set_status(p, READY);
        input_clear();
        console_write("^C\n");
        return;
    }
    terminal_cancel(p, 130);
}

bool proc_in_job(const struct process *p, const struct process *root)
{
    while (p && p->slot < SERVICE_SLOT_BASE) {
        if (p == root) { return true; }
        p = proc_task_at(p->parent);
    }
    return false;
}

void proc_job_signal(struct process *root, bool stop)
{
    uint64_t now = timer_ticks();
    for (struct process *p = proc_tasks; p; p = p->next) {
        if (!proc_live(p) || !proc_in_job(p, root)) { continue; }
        if (stop && !p->suspended_at) {
            p->suspended_at = now ? now : 1;
            run_queue_remove(&proc_runnable, &p->ready_link);
        } else if (!stop && p->suspended_at && !p->debug_stop) {
            if (p->deadline && now >= p->suspended_at) { p->deadline += now - p->suspended_at; }
            p->suspended_at = 0;
            if (p->status == READY) { proc_enqueue_ready(p); }
        }
    }
}

void proc_pipeline_stop(bool stop)
{
    for (unsigned i = 0; i < proc_channel.count; ++i) {
        struct process *p = proc_task_at(proc_channel.slots[i]);
        if (proc_live(p)) { proc_job_signal(p, stop); }
    }
    proc_channel.stopped = stop;
}

static void pipeline_suspend(void)
{
    struct process *proc_shell = proc_task_at(proc_channel.parent);
    if (!proc_live(proc_shell) || proc_shell->slot != proc_virtual_focus ||
        proc_task_at(proc_channel.slots[0])->stdin_handle) {
        return;
    }
    proc_pipeline_stop(true);
    proc_channel.attached = false;
    proc_channel.managed = true;
    proc_shell->wait_child = SERVICE_SLOT_BASE;
    ARCH_SYSCALL_RESULT(&proc_shell->context) = (uint64_t)UOS_ESTOPPED;
    proc_set_status(proc_shell, READY);
    input_clear();
    console_write("^Z\n");
}

static bool terminal_suspend(void)
{
    struct process *proc_shell = proc_task_at(proc_virtual_focus);
    if (!proc_live(proc_shell) || proc_shell->status != CHILD_WAIT || proc_shell->wait_posix || proc_shell->execs) {
        return false;
    }
    struct process *job = proc_task_at(proc_shell->wait_child);
    if (!proc_live(job) || job->parent != proc_shell->slot || job->stdin_handle) { return false; }
    proc_job_signal(job, true);
    proc_shell->wait_child = SERVICE_SLOT_BASE;
    ARCH_SYSCALL_RESULT(&proc_shell->context) = (uint64_t)UOS_ESTOPPED;
    proc_set_status(proc_shell, READY);
    input_clear();
    console_write("^Z\n");
    return true;
}

static bool completion_char(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' ||
        c == '-' || c == '/';
}

static void completion_match(const char *name, bool directory, size_t bytes, void *context)
{
    (void)bytes;
    struct completion *c = context;
    if (c->seen > 256) { return; }
    unsigned i = 0, valid = 0;
    while (c->prefix[i]) {
        if (c->prefix[i] != name[i]) { return; }
        ++i;
    }
    while (name[valid] && completion_char(name[valid])) { ++valid; }
    if (name[valid] || valid + 2 > sizeof(c->match)) { return; }
    if (++c->seen > 256) { return; }
    unsigned size = valid + (unsigned)directory;
    if (!c->proc_length) {
        proc_copy(c->match, name, valid);
        if (directory) { c->match[valid] = '/'; }
        c->proc_length = size;
    } else {
        while (i < c->proc_length && i < size && c->match[i] == (i < valid ? name[i] : '/')) { ++i; }
        c->proc_length = i;
    }
}

static void terminal_complete(struct process *p)
{
    struct terminal_line *line = &input_line;
    unsigned cursor = line->cursor;
    if (cursor < line->length && completion_char(line->bytes[cursor])) { return; }
    unsigned start = 0, base = 0;
    bool command_word = true, plain = true, escaped = false;
    char quote = 0;
    for (unsigned i = 0; i < cursor; ++i) {
        char ch = line->bytes[i];
        if (escaped) {
            escaped = false;
            continue;
        }
        if (ch == '\\') {
            plain = false;
            escaped = true;
            continue;
        }
        if (quote) {
            if (ch == quote) { quote = 0; }
            continue;
        }
        if (ch == '\'' || ch == '"') {
            quote = ch;
            plain = false;
            continue;
        }
        if (ch == ' ' || ch == ';' || ch == '|' || ch == '&' || ch == '<' || ch == '>') {
            if (ch == ';' || ch == '|' || ch == '&') {
                command_word = true;
            } else if (ch != ' ' || i > start) {
                command_word = false;
            }
            start = base = i + 1;
            plain = true;
        } else if (!completion_char(ch)) {
            plain = false;
        } else if (ch == '/') {
            base = i + 1;
        }
    }
    if (!plain || escaped || quote || (command_word && start == cursor)) { return; }
    char prefix[TERMINAL_BYTES];
    proc_copy(prefix, line->bytes + base, cursor - base);
    prefix[cursor - base] = 0;
    struct completion c = {.prefix = prefix};
    if (command_word && base == start) {
        uint64_t address = input_editor.options.commands;
        unsigned bytes = input_editor.options.command_bytes;
        if (!bytes || !proc_user_range(p, address, bytes, false)) { return; }
        char names[UOS_LINE_COMMAND_MAX];
        proc_user_copy(p, address, names, bytes, false);
        names[bytes - 1] = 0;
        for (unsigned i = 0; i < bytes && names[i]; i += (unsigned)proc_length(names + i) + 1) {
            completion_match(names + i, false, 0, &c);
        }
    } else {
        char folder[TERMINAL_BYTES] = ".", absolute[RAMFS_PATH_MAX];
        bool directory;
        if (base > start) {
            proc_copy(folder, line->bytes + start, base - start);
            folder[base - start] = 0;
        }
        if (vfs_resolve_in(process_root(p), p->cwd, folder, absolute, &directory, true) != FS_OK || !directory ||
            vfs_list(absolute, completion_match, &c) != FS_OK) {
            return;
        }
    }
    if (c.seen > 256 || c.proc_length <= cursor - base) { return; }
    unsigned extra = c.proc_length - (cursor - base);
    if (extra >= line->capacity - line->length) { return; }
    for (unsigned i = line->length + 1; i > cursor; --i) { line->bytes[i - 1 + extra] = line->bytes[i - 1]; }
    proc_copy(line->bytes + base, c.match, c.proc_length);
    line->cursor += extra;
    line->length += extra;
}

static void terminal_history(struct process *p, bool up)
{
    struct terminal_line *line = &input_line;
    unsigned depth = input_editor.depth;
    if (up ? depth >= input_editor.options.count : !depth) { return; }
    if (up && !depth) {
        input_editor.draft_length = line->length;
        input_editor.draft_cursor = line->cursor;
        proc_copy(input_editor.draft, line->bytes, line->length + 1);
    }
    depth = up ? depth + 1 : depth - 1;
    if (!depth) {
        line->length = input_editor.draft_length;
        line->cursor = input_editor.draft_cursor;
        proc_copy(line->bytes, input_editor.draft, line->length + 1);
    } else {
        unsigned slot = (input_editor.options.next + UOS_LINE_HISTORY_MAX - depth) % UOS_LINE_HISTORY_MAX;
        uint64_t address = input_editor.options.history + slot * TERMINAL_BYTES;
        if (!proc_user_range(p, address, TERMINAL_BYTES, false)) { return; }
        char entry[TERMINAL_BYTES];
        proc_user_copy(p, address, entry, sizeof(entry), false);
        unsigned n = 0;
        while (n < line->capacity && entry[n] >= ' ' && entry[n] <= '~') { ++n; }
        if (n >= line->capacity || entry[n]) { return; }
        proc_copy(line->bytes, entry, n + 1);
        line->length = line->cursor = n;
    }
    input_editor.depth = depth;
}

static void terminal_deliver(struct process *p, int ch)
{
    if (!p->input_capacity) {
        int key = terminal_key(&raw_keys, ch);
        if (key == CONSOLE_NO_INPUT || !key || key > CONSOLE_KEY_PAGE_DOWN) { return; }
        if ((proc_tty_mode(p) & (UOS_TTY_ICANON | UOS_TTY_ECHO)) == UOS_TTY_ECHO && key >= 32 && key <= 126) {
            console_putc((char)key);
        }
        ARCH_SYSCALL_RESULT(&p->context) = (uint64_t)(key == CONSOLE_RX_ERROR ? UOS_ERROR : key == '\r' ? '\n' : key);
        deadline_remove(&p->wake);
        proc_set_status(p, READY);
        return;
    }
    if ((ch == 3 || ch == 26) && !(proc_tty_mode(p) & UOS_TTY_ISIG)) { return; }
    unsigned previous = input_line.length, cursor = input_line.cursor;
    enum terminal_action a = terminal_feed(&input_line, ch);
    bool echo = (proc_tty_mode(p) & UOS_TTY_ECHO) != 0;
    if (a == TERM_ECHO && echo) {
        console_putc((char)ch);
    } else if (a == TERM_ERASE && echo) {
        console_write("\b \b");
    } else if ((a == TERM_CLEAR || a == TERM_REDRAW) && echo) {
        terminal_redraw(&input_line, previous, cursor);
    } else if (a == TERM_CANCEL) {
        terminal_interrupt(p);
    } else if (input_editor.enabled && (a == TERM_COMPLETE || a == TERM_UP || a == TERM_DOWN)) {
        if (a == TERM_COMPLETE) {
            terminal_complete(p);
        } else {
            terminal_history(p, a == TERM_UP);
        }
        if (echo && (previous != input_line.length || cursor != input_line.cursor || a != TERM_COMPLETE)) {
            terminal_redraw(&input_line, previous, cursor);
        }
    } else if (a == TERM_LINE || a == TERM_REJECT || a == TERM_EOF || a == TERM_RX_REJECT) {
        if (a == TERM_RX_REJECT || echo) {
            console_write(a == TERM_RX_REJECT ? "\nSerial receive error; input discarded.\n" : "\n");
        }
        ARCH_SYSCALL_RESULT(&p->context) = (uint64_t)(a == TERM_EOF ? UOS_EOF : UOS_ERROR);
        if (a == TERM_LINE) {
            /* The blocked process cannot change its mappings while waiting.
             * Recheck before the final copy so future mapping changes fail closed. */
            if (proc_user_range(p, p->input_address, input_line.length + 1, true)) {
                proc_user_copy(p, p->input_address, input_line.bytes, input_line.length + 1, true);
                ARCH_SYSCALL_RESULT(&p->context) = input_line.length;
                ++p->lines;
            } else {
                ARCH_SYSCALL_RESULT(&p->context) = (uint64_t)UOS_EFAULT;
            }
        }
        proc_set_status(p, READY);
        p->input_address = 0;
        proc_zero(&input_line, sizeof(input_line));
        proc_zero(&input_editor, sizeof(input_editor));
    }
}

static void vt_select(unsigned vt)
{
    if (vt == proc_virtual_focus || vt >= proc_virtual_count || !proc_live(proc_task_at(vt))) { return; }
    proc_virtual_focus = vt;
    framebuffer_console_vts_select(vt);
    uart_putc('\r');
    uart_putc('\n');
    const char *label = "[OurOS VT ";
    while (*label) { uart_putc(*label++); }
    uart_putc((char)('1' + vt));
    uart_putc(']');
    uart_putc('\r');
    uart_putc('\n');
}

static int vt_key(void)
{
    static int cpu_action;
    int ch = console_getc();
#if defined(OUROS_PI5) || defined(OUROS_RPI_ZERO2W)
    bool multicore = false;
#else
    bool multicore = proc_runnable.online != 0 && !proc_desktop_session;
#endif
    if (proc_virtual_count <= 1 && !multicore) { return ch; }
    if (proc_virtual_count > 1 && ch >= CONSOLE_KEY_VT1 && ch <= CONSOLE_KEY_VT4) {
        vt_select((unsigned)(ch - CONSOLE_KEY_VT1));
        return CONSOLE_NO_INPUT;
    }
    if (proc_vt_prefix && ch != CONSOLE_NO_INPUT) {
        proc_vt_prefix = false;
        if (cpu_action && ch >= '1' && ch <= '7') {
            if (!proc_cpu_session_request((unsigned)(ch - '0'), cpu_action == '+')) {
                console_write("\nCPU session request unavailable.\n");
            }
            cpu_action = 0;
            return CONSOLE_NO_INPUT;
        }
        if (!cpu_action && multicore && (ch == '+' || ch == '-')) {
            cpu_action = ch;
            proc_vt_prefix = true;
            return CONSOLE_NO_INPUT;
        }
        cpu_action = 0;
        if (proc_virtual_count > 1 && ch >= '1' && ch <= '4') {
            vt_select((unsigned)(ch - '1'));
            return CONSOLE_NO_INPUT;
        }
    }
    if (ch == 30) {
        cpu_action = 0;
        proc_vt_prefix = true;
        return CONSOLE_NO_INPUT;
    }
    return ch;
}

static bool stream_key(const struct process *p, int *key)
{
    unsigned flags = proc_tty_mode(p);
    int ch = *key;
    if (flags & UOS_TTY_ICANON) {
        if (ch == 8 || ch == 127) {
            if (input_count) {
                unsigned tail = (input_head + input_count - 1) % TERMINAL_BYTES;
                if (input_queue[tail] != '\n' && input_queue[tail] != '\r') {
                    input_queue[tail] = 0;
                    --input_count;
                    if (flags & UOS_TTY_ECHO) { console_write("\b \b"); }
                }
            }
            return false;
        }
        if (ch == '\r') { ch = '\n'; }
        if (ch != '\n' && ch != '\t' && (ch < 32 || ch >= 127)) { return false; }
        *key = ch;
    }
    if ((flags & UOS_TTY_ECHO) && (ch == '\n' || ch == '\t' || (ch >= 32 && ch < 127))) {
        console_terminal_putc((char)ch, (flags & UOS_TTY_OPOST) != 0);
    }
    return true;
}

void proc_terminal_poll(void)
{
    if (proc_virtual_count > 1 && !proc_live(proc_task_at(proc_virtual_focus))) {
        for (unsigned vt = 0; vt < proc_virtual_count; ++vt) {
            if (proc_live(proc_task_at(vt))) {
                vt_select(vt);
                break;
            }
        }
    }
    if (proc_desktop_session) {
        for (unsigned vt = 0; vt < VT_COUNT; ++vt) {
            if (!proc_desktop_masters[vt]) { continue; }
            uint8_t bytes[256];
            int64_t n = local_socket_pty_read(proc_desktop_masters[vt], bytes, sizeof(bytes));
            for (int64_t i = 0; i < n; ++i) {
                framebuffer_console_vt_putc(vt, (char)bytes[i]);
                if (vt == proc_virtual_focus) { uart_putc((char)bytes[i]); }
            }
        }
        static const char *const keys[] = {"\033[A", "\033[B",  "\033[C",  "\033[D", "\033[H",
                                           "\033[F", "\033[3~", "\033[5~", "\033[6~"};
        for (unsigned i = 0; i < 32; ++i) {
            int key = vt_key();
            if (key < 0) { break; }
            uint8_t ch = (uint8_t)key;
            struct local_packet packet = {.data = &ch, .bytes = 1};
            if (key >= CONSOLE_KEY_UP && key <= CONSOLE_KEY_PAGE_DOWN) {
                packet.data = (const uint8_t *)keys[key - CONSOLE_KEY_UP];
                packet.bytes = (unsigned)proc_length((const char *)packet.data);
            }
            uint64_t master = proc_desktop_masters[proc_virtual_focus];
            if (master) {
                (void)local_socket_send(master, &packet);
                proc_pty_notify(master);
            }
        }
        return;
    }
    if (proc_channel.proc_active && proc_channel.attached &&
        proc_task_at(proc_channel.parent)->vt == proc_virtual_focus) {
        if (!proc_interactive || !proc_live(proc_task_at(proc_channel.parent))) { return; }
        for (unsigned i = 0; i < 32; ++i) {
            int ch = vt_key();
            if (ch < 0) { break; }
            if (ch == 26) {
                pipeline_suspend();
                break;
            }
            if (ch != 3) { continue; }
            proc_channel.cancelled = true;
            proc_pipeline_cancel();
            input_clear();
            console_write("^C\n");
            break;
        }
        return;
    }
    unsigned owner = proc_terminal_owner();
    if (owner >= proc_total || !proc_live(proc_task_at(owner))) { return; }
    struct process *p = proc_task_at(owner);
    unsigned work = 0;
    while (p->status == INPUT_WAIT && input_count && work++ < 32) {
        int ch = input_queue[input_head];
        input_queue[input_head] = 0;
        input_head = (input_head + 1) % TERMINAL_BYTES;
        --input_count;
        terminal_deliver(p, ch);
    }
    /* Bounded polling on timer/idle scheduling points, never a blocking
     * UART read in exception context. Ctrl+C also stops non-reading loops. */
    for (unsigned i = 0; i < 32 && proc_live(p); ++i) {
        int ch = vt_key();
        if (ch == CONSOLE_NO_INPUT) { break; }
        if (ch == CONSOLE_RX_ERROR) {
            if (input_dropping) {
                terminal_cancel(p, 75);
            } else if (p->status == INPUT_WAIT) {
                terminal_deliver(p, ch);
                input_clear();
            } else {
                input_clear();
                console_write("\nSerial receive error; input discarded.\n");
            }
            break;
        }
        if ((proc_tty_mode(p) & UOS_TTY_ISIG) && ch == 3) {
            terminal_interrupt(p);
            break;
        }
        if ((proc_tty_mode(p) & UOS_TTY_ISIG) && ch == 26) {
            (void)terminal_suspend();
            break;
        }
        if (input_dropping) {
            if (ch == '\r' || ch == '\n') { terminal_cancel(p, 75); }
            continue;
        }
        if (p->tty_stream && !stream_key(p, &ch)) { continue; }
        if (p->status == INPUT_WAIT && !input_count) {
            terminal_deliver(p, ch);
        } else if (input_count < TERMINAL_BYTES) {
            input_queue[(input_head + input_count) % TERMINAL_BYTES] = (unsigned char)ch;
            ++input_count;
        } else {
            input_dropping = true;
            input_count = input_head = 0;
            if (ch == '\r' || ch == '\n') { terminal_cancel(p, 75); }
        }
    }
}

void process_desktop_size(unsigned vt, unsigned columns, unsigned rows)
{
    if (proc_desktop_session && vt < VT_COUNT && proc_desktop_masters[vt]) {
        uint64_t master = proc_desktop_masters[vt];
        struct uos_tty_size size = {columns, rows};
        if (!local_socket_pty_ioctl(master, UOS_IOCTL_PTY_RESIZE, &size)) { proc_pty_notify(master); }
    }
}

unsigned process_desktop_paste(unsigned vt, const void *text, unsigned bytes)
{
    if (!proc_desktop_session || vt >= VT_COUNT || !proc_desktop_masters[vt] || !bytes) { return 0; }
    uint64_t master = proc_desktop_masters[vt];
    struct local_packet packet = {.data = text, .bytes = bytes};
    int64_t written = local_socket_send(master, &packet);
    proc_pty_notify(master);
    return written > 0 ? (unsigned)written : 0;
}

bool process_desktop_client(uint64_t owner)
{
    const struct process *p = proc_task(owner, true);
    return proc_desktop_session && proc_foreground_slot(p) < SERVICE_SLOT_BASE && p->vt < VT_COUNT &&
        !p->namespaces.ipc && !p->namespaces.mount && p->permissions == UOS_POLICY_ALL;
}

unsigned process_desktop_uid(unsigned vt)
{
    if (!proc_desktop_session || vt >= VT_COUNT) { return UINT32_MAX; }
    unsigned owner = proc_terminal_owner_on(vt);
    if (owner >= SERVICE_SLOT_BASE) { return UINT32_MAX; }
    const struct process *p = proc_task_at(owner);
    return p ? p->uid : UINT32_MAX;
}

int64_t proc_pty_read_key(struct process *p)
{
    for (unsigned i = 0; i < 16; ++i) {
        unsigned char ch;
        int64_t n = local_socket_pty_read(p->numbered[0].token, &ch, 1);
        if (n <= 0) { return n ? n : UOS_EOF; }
        int key = terminal_key(&p->pty_keys, ch);
        if (key != CONSOLE_NO_INPUT && key) { return key == '\r' ? '\n' : key; }
    }
    return UOS_EAGAIN;
}

int64_t proc_pty_read_line(struct process *p, uint64_t address, unsigned capacity)
{
    unsigned char line[UOS_LOCAL_MSG_MAX + 1];
    uint64_t token = process_pty(p);
    if (!token || !(local_socket_pty_mode(token, 0, false) & UOS_TTY_ICANON)) { return UOS_ENOTTY; }
    if (!proc_user_range(p, address, capacity, true)) { return UOS_EFAULT; }
    int64_t n = local_socket_pty_read(token, line, sizeof(line) - 1);
    if (n <= 0) { return n ? n : UOS_EOF; }
    if (line[n - 1] == '\n') { --n; }
    if (n >= capacity) { return UOS_EMSGSIZE; }
    line[n] = 0;
    proc_user_copy(p, address, line, (size_t)n + 1, true);
    return n;
}
