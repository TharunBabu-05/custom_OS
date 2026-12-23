#include "crypto.h"
#include "libc.h"
#include "p256.h"
#include "ssh2.h"
#include "tcp_io.h"
#include "text_io.h"
#include "tls_net.h"

enum { CHANNEL_WINDOW = 4096, COMMAND_BYTES = 128 };
static const char known_hosts_path[] = "/data/known_hosts";
struct channel {
    uint32_t peer, window, maximum;
    struct uos_tty_size size;
    bool terminal, eof, sftp;
};
struct ssh_transport {
    struct tls_net tcp;
    bool numbered;
};
static uint64_t ssh_clock(void *context)
{
    (void)context;
    int64_t now = uos_time_ms();
    return now < 0 ? 0 : (uint64_t)now;
}

static int64_t transport_wait(struct ssh_transport *transport, unsigned events, unsigned timeout)
{
    if (!transport->numbered) { return uos_socket_wait(UOS_EVENT_TCP, transport->tcp.socket, events, timeout); }
    struct uos_poll_fd entry = {.fd = (int)transport->tcp.socket, .events = events};
    int64_t ready = uos_poll(&entry, 1, timeout);
    return ready > 0 ? entry.revents : ready;
}
static bool numbered_transfer(struct ssh_transport *transport, void *out, const void *in, size_t bytes)
{
    for (size_t at = 0; at < bytes;) {
        int64_t left = transport->tcp.deadline - uos_time_ms();
        if (left <= 0) { return false; }
        size_t size = bytes - at;
        if (size > UOS_TCP_MAX_BYTES) { size = UOS_TCP_MAX_BYTES; }
        unsigned fd = (unsigned)transport->tcp.socket;
        int64_t n =
            out ? uos_nfd_read(fd, (uint8_t *)out + at, size) : uos_nfd_write(fd, (const uint8_t *)in + at, size);
        if (n == UOS_EAGAIN) {
            unsigned timeout = left > UOS_WAIT_MAX_MS ? UOS_WAIT_MAX_MS : (unsigned)left;
            if (transport_wait(transport, out ? UOS_EVENT_READ : UOS_EVENT_WRITE, timeout) < 0) { return false; }
        } else if (n <= 0 || (uint64_t)n > size) {
            return false;
        } else {
            at += (size_t)n;
        }
    }
    return true;
}
static bool read_tcp(void *context, void *out, size_t bytes)
{
    struct ssh_transport *transport = context;
    return transport->numbered ? numbered_transfer(transport, out, NULL, bytes)
                               : !tcp_read_exact(transport->tcp.socket, out, bytes, transport->tcp.deadline);
}
static bool write_tcp(void *context, const void *data, size_t bytes)
{
    struct ssh_transport *transport = context;
    return transport->numbered ? numbered_transfer(transport, NULL, data, bytes)
                               : !tcp_write_all(transport->tcp.socket, data, bytes, transport->tcp.deadline);
}
static bool random_bytes(void *context, void *out, size_t bytes)
{
    (void)context;
    return !uos_random(out, bytes);
}

static bool send_channel(struct ssh_peer *ssh, uint8_t type, uint32_t recipient)
{
    uint8_t bytes[5];
    struct ssh_message out = {.p = bytes, .cap = sizeof(bytes)};
    ssh_push_byte(&out, type);
    ssh_push_uint(&out, recipient);
    return ssh_send(ssh, &out);
}
static bool window_adjust(struct ssh_peer *ssh, struct channel *c, uint32_t count)
{
    uint8_t bytes[9];
    struct ssh_message message = {.p = bytes, .cap = sizeof(bytes)};
    ssh_push_byte(&message, 93);
    ssh_push_uint(&message, c->peer);
    ssh_push_uint(&message, count);
    return ssh_send(ssh, &message);
}
static bool channel_data(struct ssh_peer *ssh, struct channel *c, const void *data, size_t n)
{
    uint8_t bytes[521];
    struct ssh_message message = {.p = bytes, .cap = sizeof(bytes)};
    ssh_push_byte(&message, 94);
    ssh_push_uint(&message, c->peer);
    ssh_push_string(&message, data, n);
    if (n > c->window || n > c->maximum || !ssh_send(ssh, &message)) { return false; }
    c->window -= (uint32_t)n;
    return true;
}
static bool add_window(struct channel *c, struct ssh_fields *message)
{
    uint32_t extra = ssh_uint(message);
    if (!ssh_end(message) || extra > UINT32_MAX - c->window) { return false; }
    c->window += extra;
    return true;
}
static bool open_channel(struct ssh_peer *ssh, bool server, struct channel *c)
{
    uint8_t bytes[32];
    struct ssh_message out = {.p = bytes, .cap = sizeof(bytes)};
    struct ssh_fields input;
    if (!server) {
        ssh_push_byte(&out, 90);
        ssh_push_text(&out, "session");
        ssh_push_uint(&out, 0);
        ssh_push_uint(&out, CHANNEL_WINDOW);
        ssh_push_uint(&out, SSH_APPLICATION_MAX);
        if (!ssh_send(ssh, &out) || !ssh_receive(ssh, &input) || ssh_byte(&input) != 91 || ssh_uint(&input)) {
            return false;
        }
    } else {
        if (!ssh_receive(ssh, &input) || ssh_byte(&input) != 90 || !ssh_equal(ssh_string(&input), "session")) {
            return false;
        }
    }
    c->peer = ssh_uint(&input);
    c->window = ssh_uint(&input);
    c->maximum = ssh_uint(&input);
    if (!ssh_end(&input) || !c->maximum) { return false; }
    if (!server) { return true; }
    ssh_push_byte(&out, 91);
    ssh_push_uint(&out, c->peer);
    ssh_push_uint(&out, 0);
    ssh_push_uint(&out, CHANNEL_WINDOW);
    ssh_push_uint(&out, SSH_APPLICATION_MAX);
    return ssh_send(ssh, &out);
}
static bool command_request(struct ssh_peer *ssh, struct channel *c, char text[COMMAND_BYTES], bool *shell)
{
    for (unsigned i = 0; i < 16; ++i) {
        struct ssh_fields r;
        if (!ssh_receive(ssh, &r)) { return false; }
        uint8_t type = ssh_byte(&r);
        if (type == 80) {
            (void)ssh_string(&r);
            bool reply = ssh_byte(&r) != 0;
            if (r.bad) { return false; }
            if (reply) {
                uint8_t failure = 82;
                struct ssh_message msg = {&failure, 1, 1, false};
                if (!ssh_send(ssh, &msg)) { return false; }
            }
            continue;
        }
        if (ssh_uint(&r) != 0) { return false; }
        if (type == 93) {
            if (!add_window(c, &r)) { return false; }
            continue;
        }
        if (type != 98) { return false; }
        struct ssh_fields request = ssh_string(&r);
        bool reply = ssh_byte(&r) != 0;
        bool accepted = false, start = false;
        if (ssh_equal(request, "exec")) {
            struct ssh_fields command = ssh_string(&r);
            if (ssh_end(&r) && !command.bad && command.n && command.n < COMMAND_BYTES &&
                !memchr(command.p, 0, command.n)) {
                memcpy(text, command.p, command.n);
                text[command.n] = 0;
                accepted = start = true;
            }
        } else if (ssh_equal(request, "shell") && ssh_end(&r)) {
            *shell = true;
            accepted = start = true;
        } else if (ssh_equal(request, "subsystem")) {
            struct ssh_fields subsystem = ssh_string(&r);
            if (!c->terminal && ssh_equal(subsystem, "sftp") && ssh_end(&r)) {
                c->sftp = true;
                accepted = start = true;
            }
        } else if (ssh_equal(request, "pty-req") && !c->terminal) {
            struct ssh_fields name = ssh_string(&r);
            uint32_t columns = ssh_uint(&r), rows = ssh_uint(&r);
            (void)ssh_uint(&r);
            (void)ssh_uint(&r);
            struct ssh_fields modes = ssh_string(&r);
            accepted = ssh_end(&r) && !name.bad && name.n <= 64 && columns <= 1024 && rows <= 1024 && !modes.bad &&
                modes.n && modes.n <= 512 && !modes.p[modes.n - 1];
            c->terminal = accepted;
            if (accepted) { c->size = (struct uos_tty_size){columns ? columns : 80, rows ? rows : 24}; }
        }
        if (reply && !send_channel(ssh, accepted ? 99 : 100, c->peer)) { return false; }
        if (start) { return true; }
    }
    return false;
}
static void close_pipe(int descriptors[2])
{
    for (unsigned i = 0; i < 2; ++i) {
        if (descriptors[i] >= 0) {
            (void)uos_nfd_close((unsigned)descriptors[i]);
            descriptors[i] = -1;
        }
    }
}

/* SFTP v3 regular-file subset. Incoming uploads remain private until CLOSE.
 * An aborted session loses only its bounded RAM staging buffer. */
enum { SFTP_LIMIT = 256 * 1024, SFTP_PACKET = 32768 + 64 };
static unsigned char sftp_packet[SFTP_PACKET], sftp_upload[SFTP_LIMIT], sftp_response[8192];
static bool sftp_read(void *data, size_t bytes)
{
    unsigned char *p = data;
    while (bytes) {
        int64_t n = uos_stdin(p, bytes > 512 ? 512 : bytes);
        if (n <= 0 || (uint64_t)n > bytes) { return false; }
        p += n;
        bytes -= (size_t)n;
    }
    return true;
}
static uint64_t sftp_uint64(struct ssh_fields *r)
{
    uint64_t high = ssh_uint(r);
    return high << 32 | ssh_uint(r);
}
static void sftp_push64(struct ssh_message *w, uint64_t value)
{
    ssh_push_uint(w, (uint32_t)(value >> 32));
    ssh_push_uint(w, (uint32_t)value);
}
static bool sftp_send(struct ssh_message *w)
{
    unsigned char size[4];
    struct ssh_message header = {.p = size, .cap = sizeof(size)};
    ssh_push_uint(&header, (uint32_t)w->n);
    return !w->bad && text_write(size, sizeof(size)) && text_write(w->p, w->n);
}
static bool sftp_path(struct ssh_fields *r, char path[256])
{
    struct ssh_fields field = ssh_string(r);
    if (field.bad || !field.n || field.n >= 255 || memchr(field.p, 0, field.n)) { return false; }
    size_t prefix = field.p[0] == '/' ? 0 : 1;
    path[0] = '/';
    memcpy(path + prefix, field.p, field.n);
    size_t length = prefix + field.n;
    path[length] = 0;
    if (text_equal(path, "/.")) {
        path[1] = 0;
        return true;
    }
    /* The process namespace exposes a virtual /proc even with a private root. */
    if (!strncmp(path, "/proc", 5) && (!path[5] || path[5] == '/')) { return false; }
    for (size_t at = 1; at < length;) {
        size_t start = at;
        while (at < length && path[at] != '/') { ++at; }
        size_t n = at - start;
        if (!n || (n == 1 && path[start] == '.') || (n == 2 && path[start] == '.' && path[start + 1] == '.')) {
            return false;
        }
        if (at < length && ++at == length) { return false; }
    }
    return true;
}
static void sftp_attrs(struct ssh_message *w, uint64_t bytes, bool directory)
{
    ssh_push_uint(w, 5);
    sftp_push64(w, bytes);
    ssh_push_uint(w, directory ? 0040755 : 0100644);
}
static int sftp_worker(void)
{
    char path[256], opened[256], directory[256] = {0};
    int64_t handle = -1;
    unsigned directory_index = 0;
    bool initialized = false, writing = false, failed = false;
    size_t used = 0, next = 0;
    for (;;) {
        unsigned char length[4];
        if (!sftp_read(length, sizeof(length))) { break; }
        struct ssh_fields prefix = {length, sizeof(length), false};
        unsigned bytes = ssh_uint(&prefix);
        if (!bytes || bytes > sizeof(sftp_packet) || !sftp_read(sftp_packet, bytes)) { break; }
        struct ssh_fields r = {sftp_packet, bytes, false};
        struct ssh_message w = {.p = sftp_response, .cap = sizeof(sftp_response)};
        char diagnostic[80] = {0};
        unsigned type = ssh_byte(&r), id = ssh_uint(&r), status = 8;
        if (!initialized) {
            if (type != 1 || id < 3 || !ssh_end(&r)) { break; }
            initialized = true;
            ssh_push_byte(&w, 2);
            ssh_push_uint(&w, 3);
            if (!sftp_send(&w)) { break; }
            continue;
        }
        if (r.bad) { break; }
        if (type == 16 || type == 7 || type == 17) {
            struct uos_entry entry;
            if (!sftp_path(&r, path) || !ssh_end(&r)) {
                status = 2;
            } else if (type == 16) {
                ssh_push_byte(&w, 104);
                ssh_push_uint(&w, id);
                ssh_push_uint(&w, 1);
                ssh_push_text(&w, path);
                ssh_push_text(&w, path);
                ssh_push_uint(&w, 0);
            } else if (uos_stat(path, &entry)) {
                status = 2;
            } else {
                ssh_push_byte(&w, 105);
                ssh_push_uint(&w, id);
                sftp_attrs(&w, entry.bytes, entry.type == UOS_DIRECTORY);
            }
        } else if (type == 11) {
            struct uos_entry entry;
            if (!sftp_path(&r, path) || !ssh_end(&r) || *directory) {
                status = 4;
            } else if (uos_stat(path, &entry) || entry.type != UOS_DIRECTORY) {
                status = 2;
            } else {
                memcpy(directory, path, strlen(path) + 1);
                directory_index = 0;
                ssh_push_byte(&w, 102);
                ssh_push_uint(&w, id);
                ssh_push_text(&w, "directory");
            }
        } else if (type == 12) {
            struct uos_entry entry;
            if (!*directory || !ssh_equal(ssh_string(&r), "directory") || !ssh_end(&r)) {
                status = 4;
            } else {
                int64_t result = uos_readdir(directory, directory_index, &entry);
                if (result > 0 && text_equal(directory, "/") && text_equal(entry.name, "proc")) {
                    result = uos_readdir(directory, ++directory_index, &entry);
                }
                if (result <= 0) {
                    status = result == 0 ? 1 : 4;
                } else {
                    ++directory_index;
                    ssh_push_byte(&w, 104);
                    ssh_push_uint(&w, id);
                    ssh_push_uint(&w, 1);
                    ssh_push_text(&w, entry.name);
                    ssh_push_text(&w, entry.name);
                    sftp_attrs(&w, entry.bytes, entry.type == UOS_DIRECTORY);
                }
            }
        } else if (type == 18) {
            char target[256];
            if (!sftp_path(&r, path) || !sftp_path(&r, target) || !ssh_end(&r) || writing || handle >= 0 || !path[1] ||
                !target[1]) {
                status = 4;
            } else {
                status = !uos_rename(path, target) && !uos_sync() ? 0 : 4;
            }
        } else if (type == 3) {
            if (!sftp_path(&r, path)) {
                status = 2;
            } else {
                unsigned flags = ssh_uint(&r), attrs = ssh_uint(&r);
                if (attrs & 1) { (void)sftp_uint64(&r); }
                if (attrs & 2) {
                    (void)ssh_uint(&r);
                    (void)ssh_uint(&r);
                }
                if (attrs & 4) { (void)ssh_uint(&r); } /* mode advisory */
                if (attrs & 8) {
                    (void)ssh_uint(&r);
                    (void)ssh_uint(&r);
                }
                if ((attrs & ~15u) || !ssh_end(&r) || writing || handle >= 0) {
                    status = 8;
                } else if (flags == 1 || flags == 0x1a || flags == 0x0a) {
                    struct uos_entry entry;
                    if (flags == 1) {
                        if (!uos_stat(path, &entry) && entry.type == UOS_FILE) { handle = uos_open(path, UOS_READ); }
                    } else {
                        int64_t exists = uos_stat(path, &entry);
                        if (exists || entry.type == UOS_FILE) {
                            writing = true;
                            used = next = 0;
                            failed = false;
                            if (!exists && !(flags & 16)) {
                                int64_t old = uos_open(path, UOS_READ);
                                if (old < 0 || entry.bytes > sizeof(sftp_upload)) {
                                    writing = false;
                                } else {
                                    while (used < entry.bytes) {
                                        size_t count = (size_t)entry.bytes - used;
                                        int64_t got =
                                            uos_read((uint64_t)old, sftp_upload + used, count > 512 ? 512 : count);
                                        if (got <= 0) {
                                            writing = false;
                                            break;
                                        }
                                        used += (size_t)got;
                                    }
                                }
                                if (old >= 0) { (void)uos_close((uint64_t)old); }
                            }
                        }
                    }
                    if (writing || handle >= 0) {
                        memcpy(opened, path, uos_length(path) + 1);
                        ssh_push_byte(&w, 102);
                        ssh_push_uint(&w, id);
                        ssh_push_text(&w, "file");
                    } else {
                        status = 3;
                    }
                }
                if (status == 8 && !w.n) {
                    (void)snprintf(diagnostic, sizeof(diagnostic), "Unsupported OPEN flags=%x attrs=%x", flags, attrs);
                }
            }
        } else if (type == 4 || type == 5 || type == 6 || type == 8) {
            struct ssh_fields token = ssh_string(&r);
            if (type == 4 && *directory && ssh_equal(token, "directory") && ssh_end(&r)) {
                directory[0] = 0;
                status = 0;
            } else {
                bool valid = ssh_equal(token, "file") && (writing || handle >= 0);
                if (!valid) {
                    status = 4;
                } else if (type == 4 && ssh_end(&r)) {
                    if (writing) {
                        status =
                            !failed && uos_replace(opened, sftp_upload, used) == (int64_t)used && !uos_sync() ? 0 : 4;
                        writing = false;
                        used = 0;
                    } else {
                        status = uos_close((uint64_t)handle) ? 4 : 0;
                        handle = -1;
                    }
                } else if (type == 5 && !writing) {
                    uint64_t offset = sftp_uint64(&r);
                    unsigned count = ssh_uint(&r);
                    unsigned char data[512];
                    if (!ssh_end(&r) || !count) {
                        status = 4;
                    } else {
                        int64_t n =
                            uos_pread((uint64_t)handle, data, count > sizeof(data) ? sizeof(data) : count, offset);
                        if (n <= 0) {
                            status = n == 0 ? 1 : 4;
                        } else {
                            ssh_push_byte(&w, 103);
                            ssh_push_uint(&w, id);
                            ssh_push_string(&w, data, (size_t)n);
                        }
                    }
                } else if (type == 6 && writing) {
                    uint64_t offset = sftp_uint64(&r);
                    struct ssh_fields data = ssh_string(&r);
                    if (failed || !ssh_end(&r) || data.bad || offset != next || data.n > sizeof(sftp_upload) - next) {
                        failed = true;
                        status = 4;
                    } else {
                        memcpy(sftp_upload + next, data.p, data.n);
                        next += data.n;
                        if (next > used) { used = next; }
                        status = 0;
                    }
                } else if (type == 8 && ssh_end(&r)) {
                    struct uos_file_info info;
                    if (writing || !uos_fstat((uint64_t)handle, &info)) {
                        ssh_push_byte(&w, 105);
                        ssh_push_uint(&w, id);
                        sftp_attrs(&w, writing ? used : info.bytes, false);
                    } else {
                        status = 4;
                    }
                }
            }
        }
        if (!w.n) {
            ssh_push_byte(&w, 101);
            ssh_push_uint(&w, id);
            ssh_push_uint(&w, status);
            ssh_push_text(
                &w,
                status == 0         ? "OK"
                    : status == 1   ? "EOF"
                    : diagnostic[0] ? diagnostic
                    : status == 8   ? "Unsupported"
                                    : "File request failed");
            ssh_push_text(&w, "");
        }
        if (!sftp_send(&w)) { break; }
    }
    if (handle >= 0) { (void)uos_close((uint64_t)handle); }
    return writing ? 1 : 0;
}
static int64_t start_shell(
    const char *command, bool interactive, const char *account, struct channel *c, int *master_in, int *master_out)
{
    int input[2] = {-1, -1}, output[2] = {-1, -1};
    if (c->terminal
            ? uos_pty(input, 0) || uos_ioctl((unsigned)input[0], UOS_IOCTL_PTY_RESIZE, &c->size, sizeof(c->size)) ||
                uos_ioctl((unsigned)input[0], UOS_IOCTL_TTY_SET_MODE, NULL, 0)
            : uos_pipe(input, 0) || uos_pipe(output, 0)) {
        close_pipe(input);
        close_pipe(output);
        return UOS_ERROR;
    }
    int64_t pid = uos_fork();
    if (pid) {
        if (pid > 0) {
            if (c->terminal) {
                *master_in = *master_out = input[0];
                input[0] = -1;
            } else {
                *master_in = input[1];
                *master_out = output[0];
                input[1] = output[0] = -1;
            }
        }
        close_pipe(input);
        close_pipe(output);
        return pid;
    }
    const char path[] = "/boot/SHELL.ELF";
    const char *option = interactive ? "--stream" : "-c";
    struct app_args args = {.count = interactive ? 2 : 3};
    memcpy(args.bytes, path, sizeof(path));
    args.used = sizeof(path);
    args.offset[1] = args.used;
    memcpy(args.bytes + args.used, option, strlen(option) + 1);
    args.used += (unsigned)strlen(option) + 1;
    if (!interactive) {
        args.offset[2] = args.used;
        memcpy(args.bytes + args.used, command, strlen(command) + 1);
        args.used += (unsigned)strlen(command) + 1;
    }
    unsigned from = (unsigned)(c->terminal ? input[1] : input[0]);
    unsigned to = (unsigned)(c->terminal ? input[1] : output[1]);
    bool redirected = uos_nfd_dup2(from, 0, 0) == 0 && uos_nfd_dup2(to, 1, 0) == 1 && uos_nfd_dup2(to, 2, 0) == 2;
    for (unsigned i = 0; i < 2; ++i) {
        if (input[i] >= 3) { (void)uos_nfd_close((unsigned)input[i]); }
        if (output[i] >= 3) { (void)uos_nfd_close((unsigned)output[i]); }
    }
    if (redirected && account) {
        struct uos_assume_account request = {0};
        size_t n = strlen(account);
        if (n >= sizeof(request.name)) {
            redirected = false;
        } else {
            memcpy(request.name, account, n);
            redirected = !uos_call2(
                UOS_SYS_CREDENTIALS, c->sftp ? UOS_CREDENTIAL_ASSUME_HOME : UOS_CREDENTIAL_ASSUME, (uintptr_t)&request);
        }
    }
    if (redirected && c->sftp) {
        (void)uos_call2(UOS_SYS_EXIT, account ? (unsigned)sftp_worker() : 126, 0);
    } else if (redirected) {
        (void)uos_exec(&args);
    }
    (void)uos_call2(UOS_SYS_EXIT, 126, 0);
    return UOS_ERROR;
}
static bool exit_status(struct ssh_peer *ssh, const struct channel *c, uint32_t code)
{
    uint8_t bytes[32];
    struct ssh_message message = {.p = bytes, .cap = sizeof(bytes)};
    ssh_push_byte(&message, 98);
    ssh_push_uint(&message, c->peer);
    ssh_push_text(&message, "exit-status");
    ssh_push_byte(&message, 0);
    ssh_push_uint(&message, code);
    return ssh_send(ssh, &message) && send_channel(ssh, 96, c->peer) && send_channel(ssh, 97, c->peer);
}
static bool
relay(struct ssh_peer *ssh, struct ssh_transport *transport, struct channel *c, int64_t pid, int *input, int output)
{
    uint8_t bytes[512], queue[CHANNEL_WINDOW];
    size_t queued = 0;
    int64_t now = uos_time_ms();
    while (now < transport->tcp.deadline) {
        struct uos_poll_fd out = {.fd = output, .events = UOS_EVENT_READ};
        bool progress = false;
        if (c->window && uos_poll(&out, 1, 0) > 0) {
            size_t bound = c->window < c->maximum ? c->window : c->maximum;
            int64_t n = uos_nfd_read((unsigned)output, bytes, bound < sizeof(bytes) ? bound : sizeof(bytes));
            if (n < 0 && n != UOS_EAGAIN) { return false; }
            if (!n) {
                int64_t status = uos_wait((uint64_t)pid);
                return exit_status(ssh, c, status >= 0 ? (uint32_t)status : 126);
            }
            if (n > 0) {
                if (!channel_data(ssh, c, bytes, (size_t)n)) { return false; }
                progress = true;
            }
        }
        if (queued && *input >= 0) {
            struct uos_poll_fd in = {.fd = *input, .events = UOS_EVENT_WRITE};
            if (uos_poll(&in, 1, 0) > 0) {
                int64_t written =
                    uos_nfd_write((unsigned)*input, queue, queued < sizeof(bytes) ? queued : sizeof(bytes));
                if (written <= 0) { return false; }
                queued -= (size_t)written;
                memmove(queue, queue + written, queued);
                if (!window_adjust(ssh, c, (uint32_t)written)) { return false; }
                progress = true;
            }
        }
        if (c->eof && !queued && *input >= 0) {
            if (c->terminal) {
                if (uos_ioctl((unsigned)*input, UOS_IOCTL_PTY_EOF, NULL, 0)) { return false; }
            } else {
                (void)uos_nfd_close((unsigned)*input);
            }
            *input = -1;
        }
        int64_t ready;
        if (ssh_pending(ssh)) {
            ready = UOS_EVENT_READ;
        } else if (transport->numbered && !progress) {
            /* A command can produce output or free pipe capacity while the
             * peer is waiting for a window adjustment. Wake for either side. */
            struct uos_poll_fd wait[] = {
                {.fd = (int)transport->tcp.socket, .events = UOS_EVENT_READ},
                {.fd = c->window ? output : -1, .events = UOS_EVENT_READ},
                {.fd = queued ? *input : -1, .events = UOS_EVENT_WRITE}};
            int64_t left = transport->tcp.deadline - uos_time_ms();
            if (left <= 0) { return false; }
            int64_t count =
                uos_poll(wait, sizeof(wait) / sizeof(*wait), left > UOS_WAIT_MAX_MS ? UOS_WAIT_MAX_MS : (unsigned)left);
            ready = count > 0 ? wait[0].revents : count;
        } else {
            ready = transport_wait(transport, UOS_EVENT_READ, progress ? 0 : 10);
        }
        if (ready < 0) { return false; }
        if (ready & UOS_EVENT_ERROR) { return false; }
        if (ready & (UOS_EVENT_READ | UOS_EVENT_HANGUP)) {
            struct ssh_fields r;
            enum ssh_receive_result received = ssh_receive_step(ssh, &r);
            if (received == SSH_RECEIVE_ERROR) { return false; }
            if (received == SSH_RECEIVE_CONTROL) {
                now = uos_time_ms();
                continue;
            }
            uint8_t type = ssh_byte(&r);
            if (ssh_uint(&r) != 0 || r.bad) { return false; }
            if (type == 93) {
                if (!add_window(c, &r)) { return false; }
            } else if (type == 94) {
                struct ssh_fields payload = ssh_string(&r);
                if (c->eof || !ssh_end(&r) || payload.bad || payload.n > sizeof(queue) - queued) { return false; }
                memcpy(queue + queued, payload.p, payload.n);
                queued += payload.n;
            } else if (type == 96 && ssh_end(&r)) {
                c->eof = true;
            } else if (type == 97 && ssh_end(&r)) {
                return send_channel(ssh, 97, c->peer);
            } else if (type == 98) {
                struct ssh_fields name = ssh_string(&r);
                bool reply = ssh_byte(&r) != 0;
                bool accepted = false;
                if (c->terminal && ssh_equal(name, "window-change")) {
                    struct uos_tty_size size;
                    size.columns = ssh_uint(&r);
                    size.rows = ssh_uint(&r);
                    (void)ssh_uint(&r);
                    (void)ssh_uint(&r);
                    accepted = ssh_end(&r) && !uos_ioctl((unsigned)output, UOS_IOCTL_PTY_RESIZE, &size, sizeof(size));
                }
                if (r.bad || name.bad || (reply && !send_channel(ssh, accepted ? 99 : 100, c->peer))) { return false; }
            } else {
                return false;
            }
        }
        now = uos_time_ms();
    }
    return false;
}
static bool serve_channel(struct ssh_peer *ssh, struct ssh_transport *transport, struct channel *c, const char *account)
{
    char command[COMMAND_BYTES] = {0};
    bool interactive = false;
    if (!command_request(ssh, c, command, &interactive)) { return false; }
    int input = -1, output = -1;
    int64_t pid = start_shell(command, interactive, account, c, &input, &output);
    bool ok = pid > 0 && relay(ssh, transport, c, pid, &input, output);
    if (input >= 0 && input != output) { (void)uos_nfd_close((unsigned)input); }
    if (output >= 0) { (void)uos_nfd_close((unsigned)output); }
    if (pid > 0 && !ok) { (void)uos_call4(UOS_SYS_SIGNAL_SEND, (uint64_t)pid, UOS_SIGTERM, 0, 0); }
    return ok;
}
struct sftp_client {
    struct ssh_peer *ssh;
    struct channel *channel;
    size_t first, last;
    uint8_t data[CHANNEL_WINDOW];
};

static bool sftp_client_event(struct sftp_client *client, unsigned *type)
{
    struct ssh_fields r;
    if (!ssh_receive(client->ssh, &r)) { return false; }
    *type = ssh_byte(&r);
    if (ssh_uint(&r) != 0 || r.bad) { return false; }
    if (*type == 93) { return add_window(client->channel, &r); }
    if (*type == 94) {
        struct ssh_fields payload = ssh_string(&r);
        size_t retained = client->last - client->first;
        if (!ssh_end(&r) || payload.bad || !payload.n || payload.n > sizeof(client->data) - retained) { return false; }
        memmove(client->data, client->data + client->first, retained);
        memcpy(client->data + retained, payload.p, payload.n);
        client->first = 0;
        client->last = retained + payload.n;
        return window_adjust(client->ssh, client->channel, (uint32_t)payload.n);
    }
    return *type == 99 && ssh_end(&r);
}

static bool sftp_client_read(struct sftp_client *client, void *out, size_t bytes)
{
    uint8_t *p = out;
    while (bytes) {
        size_t count = client->last - client->first;
        if (!count) {
            unsigned type;
            if (!sftp_client_event(client, &type) || (type != 93 && type != 94)) { return false; }
            continue;
        }
        if (count > bytes) { count = bytes; }
        memcpy(p, client->data + client->first, count);
        client->first += count;
        p += count;
        bytes -= count;
    }
    return true;
}

static bool sftp_client_request(struct sftp_client *client, struct ssh_message *w, struct ssh_fields *reply)
{
    uint8_t length[4];
    struct ssh_message prefix = {.p = length, .cap = sizeof(length)};
    ssh_push_uint(&prefix, (uint32_t)w->n);
    if (w->bad) { return false; }
    for (size_t at = 0; at < sizeof(length) + w->n;) {
        bool header = at < sizeof(length);
        size_t count = header ? sizeof(length) - at : sizeof(length) + w->n - at;
        if (count > 512) { count = 512; }
        if (count > client->channel->window) { count = client->channel->window; }
        if (count > client->channel->maximum) { count = client->channel->maximum; }
        if (!count) {
            unsigned type;
            if (!sftp_client_event(client, &type) || type != 93) { return false; }
            continue;
        }
        if (!channel_data(client->ssh, client->channel, header ? length + at : w->p + at - sizeof(length), count)) {
            return false;
        }
        at += count;
    }
    if (!sftp_client_read(client, length, sizeof(length))) { return false; }
    struct ssh_fields size = {length, sizeof(length), false};
    unsigned n = ssh_uint(&size);
    if (!n || n > sizeof(sftp_response) || !sftp_client_read(client, sftp_response, n)) { return false; }
    *reply = (struct ssh_fields){sftp_response, n, false};
    return true;
}

static bool sftp_status(struct ssh_fields *reply, unsigned code)
{
    if (ssh_uint(reply) != code) { return false; }
    (void)ssh_string(reply);
    (void)ssh_string(reply);
    return ssh_end(reply);
}

static int sftp_copy(struct ssh_peer *ssh, struct channel *c, bool upload, const char *local, const char *remote)
{
    size_t total = 0;
    if (upload && !tls_file(local, sftp_upload, sizeof(sftp_upload), &total)) { return 1; }
    struct sftp_client client = {.ssh = ssh, .channel = c};
    uint8_t buffer[640], handle[128];
    struct ssh_message w = {.p = buffer, .cap = sizeof(buffer)};
    struct ssh_fields reply;
    ssh_push_byte(&w, 98);
    ssh_push_uint(&w, c->peer);
    ssh_push_text(&w, "subsystem");
    ssh_push_byte(&w, 1);
    ssh_push_text(&w, "sftp");
    if (!ssh_send(ssh, &w)) { return 1; }
    unsigned type;
    do {
        if (!sftp_client_event(&client, &type)) { return 1; }
    } while (type == 93);
    if (type != 99) { return 1; }
    w.n = 0;
    ssh_push_byte(&w, 1);
    ssh_push_uint(&w, 3);
    if (!sftp_client_request(&client, &w, &reply) || ssh_byte(&reply) != 2 || ssh_uint(&reply) != 3) { return 1; }
    while (reply.n && !reply.bad) {
        (void)ssh_string(&reply);
        (void)ssh_string(&reply);
    }
    if (!ssh_end(&reply)) { return 1; }
    unsigned id = 1;
    w.n = 0;
    ssh_push_byte(&w, 3);
    ssh_push_uint(&w, id);
    ssh_push_text(&w, remote);
    ssh_push_uint(&w, upload ? 0x1a : 1);
    ssh_push_uint(&w, 0);
    if (!sftp_client_request(&client, &w, &reply) || ssh_byte(&reply) != 102 || ssh_uint(&reply) != id) { return 1; }
    struct ssh_fields token = ssh_string(&reply);
    if (!ssh_end(&reply) || !token.n || token.n > sizeof(handle)) { return 1; }
    memcpy(handle, token.p, token.n);
    size_t offset = 0;
    while (!upload || offset < total) {
        size_t count = upload && total - offset < 480 ? total - offset : 480;
        w.n = 0;
        ssh_push_byte(&w, upload ? 6 : 5);
        ssh_push_uint(&w, ++id);
        ssh_push_string(&w, handle, token.n);
        sftp_push64(&w, offset);
        if (upload) {
            ssh_push_string(&w, sftp_upload + offset, count);
        } else {
            ssh_push_uint(&w, (uint32_t)count);
        }
        if (!sftp_client_request(&client, &w, &reply)) { return 1; }
        type = ssh_byte(&reply);
        if (ssh_uint(&reply) != id) { return 1; }
        if (type == 101 && !upload && sftp_status(&reply, 1)) { break; }
        if (upload) {
            if (type != 101 || !sftp_status(&reply, 0)) { return 1; }
        } else {
            struct ssh_fields data = ssh_string(&reply);
            if (type != 103 || !ssh_end(&reply) || !data.n || data.n > count || data.n > sizeof(sftp_upload) - offset) {
                return 1;
            }
            count = data.n;
            memcpy(sftp_upload + offset, data.p, count);
        }
        offset += count;
    }
    w.n = 0;
    ssh_push_byte(&w, 4);
    ssh_push_uint(&w, ++id);
    ssh_push_string(&w, handle, token.n);
    if (!sftp_client_request(&client, &w, &reply) || ssh_byte(&reply) != 101 || ssh_uint(&reply) != id ||
        !sftp_status(&reply, 0) ||
        (!upload && (uos_replace(local, sftp_upload, offset) != (int64_t)offset || uos_sync()))) {
        return 1;
    }
    (void)send_channel(ssh, 96, c->peer);
    (void)send_channel(ssh, 97, c->peer);
    printf("SFTP transferred %u bytes\n", (unsigned)offset);
    return 0;
}

static int client_command(struct ssh_peer *ssh, struct channel *c, const char *command)
{
    uint8_t bytes[COMMAND_BYTES + 32];
    struct ssh_message out = {.p = bytes, .cap = sizeof(bytes)};
    ssh_push_byte(&out, 98);
    ssh_push_uint(&out, c->peer);
    ssh_push_text(&out, "exec");
    ssh_push_byte(&out, 1);
    ssh_push_text(&out, command);
    if (!ssh_send(ssh, &out) || !send_channel(ssh, 96, c->peer)) { return 1; }
    int status = 1;
    for (;;) {
        struct ssh_fields r;
        if (!ssh_receive(ssh, &r)) { return 1; }
        uint8_t type = ssh_byte(&r);
        if (ssh_uint(&r) != 0 || r.bad) { return 1; }
        if (type == 94 || type == 95) {
            if (type == 95 && ssh_uint(&r) != 1) { return 1; }
            struct ssh_fields payload = ssh_string(&r);
            if (!ssh_end(&r) || payload.bad || payload.n > CHANNEL_WINDOW || !text_write(payload.p, payload.n) ||
                !window_adjust(ssh, c, (uint32_t)payload.n)) {
                return 1;
            }
        } else if (type == 93) {
            if (!add_window(c, &r)) { return 1; }
        } else if (type == 98) {
            bool exit = ssh_equal(ssh_string(&r), "exit-status");
            bool reply = ssh_byte(&r) != 0;
            if (exit) {
                uint32_t code = ssh_uint(&r);
                if (!ssh_end(&r)) { return 1; }
                status = code < 256 ? (int)code : 1;
            }
            if (reply && !send_channel(ssh, exit ? 99 : 100, c->peer)) { return 1; }
        } else if (type == 97 && ssh_end(&r)) {
            (void)send_channel(ssh, 97, c->peer);
            return status;
        } else if (type != 96 && type != 99) {
            return 1;
        }
    }
}
static int64_t accept_client(uint64_t listener, int64_t deadline)
{
    int64_t client = UOS_EAGAIN;
    while (client == UOS_EAGAIN && uos_time_ms() < deadline) {
        int64_t ready = uos_socket_wait(UOS_EVENT_TCP, (uint64_t)listener, UOS_EVENT_READ, 1000);
        if (ready < 0) {
            client = ready;
            break;
        }
        client = uos_tcp_accept((uint64_t)listener);
    }
    return client;
}

static void reap_sessions(uint64_t jobs[2], bool block)
{
    for (unsigned i = 0; i < 2; ++i) {
        if (!jobs[i]) { continue; }
        int status;
        int64_t result = uos_call4(UOS_SYS_WAITPID, jobs[i], (uintptr_t)&status, block ? 0 : 1, 0);
        if (result) { jobs[i] = 0; }
    }
}
static size_t keyring_sign_ssh(void *context, const uint8_t digest[32], uint8_t der[72])
{
    int64_t bytes = uos_key_sign(*(const uint64_t *)context, digest, der);
    return bytes > 0 ? (size_t)bytes : 0;
}

static int install_known_hosts(void)
{
    struct uos_credentials identity;
    char path[256];
    unsigned char text[4096];
    size_t bytes;
    if (uos_argc() != 3 || uos_arg(2, path, sizeof(path)) <= 0 ||
        uos_call2(UOS_SYS_CREDENTIALS, UOS_CREDENTIAL_INFO, (uintptr_t)&identity) || identity.uid ||
        !tls_file(path, text, sizeof(text), &bytes) || !ssh_known_hosts(text, bytes, NULL, 0, NULL)) {
        uos_puts("ssh: known_hosts import rejected\n");
        return 1;
    }
    if (uos_replace(known_hosts_path, text, bytes) != (int64_t)bytes || uos_sync()) {
        uos_puts("ssh: known_hosts storage error\n");
        return 1;
    }
    uos_puts("ssh: known_hosts installed\n");
    return 0;
}

static bool authorization_path(const char *path)
{
    if (path[0] != '/' || strstr(path, "/..")) { return false; }
    return !strncmp(path, "/boot/", 6) || !strncmp(path, "/data/.ssh/", 11);
}

int app_main(void)
{
    char mode[16], port_text[8], username[64], path[256], command[COMMAND_BYTES] = {0};
    int64_t argc = uos_argc();
    unsigned port, seconds = 90;
    unsigned rekey_bytes = 0, rekey_seconds = 0;
    bool have_mode = argc >= 2 && uos_arg(1, mode, sizeof(mode)) > 0;
    if (have_mode && text_equal(mode, "trustfile")) { return install_known_hosts(); }
    const char *option = getenv("SSH_REKEY_BYTES");
    bool valid_rekey = !option || (text_count(option, 1u << 29, &rekey_bytes) && rekey_bytes >= 4096);
    option = getenv("SSH_REKEY_SECONDS");
    if (!valid_rekey || (option && (!text_count(option, 86400, &rekey_seconds) || !rekey_seconds))) {
        uos_puts("ssh: invalid rekey limit\n");
        return 2;
    }
    bool account_mode = have_mode && text_equal(mode, "listen-account");
    bool repeat = account_mode || (have_mode && text_equal(mode, "listen"));
    bool server = repeat || (have_mode && text_equal(mode, "serve"));
    if (!have_mode || (server ? argc < 6 || argc > 7 : argc != 7) || uos_arg(2, port_text, sizeof(port_text)) <= 0 ||
        !text_count(port_text, 65535, &port) || !port || uos_arg(3, username, sizeof(username)) <= 0 ||
        (server && argc == 7 &&
         (uos_arg(6, mode, sizeof(mode)) <= 0 || !text_count(mode, 300, &seconds) || !seconds)) ||
        (!server && uos_arg(6, command, sizeof(command)) <= 0)) {
        uos_puts(
            "Usage: ssh serve|listen|listen-account PORT USER HOST-KEY.BIN|@KEY AUTH-PUBLIC.BIN [SECONDS]\n"
            "       ssh ADDRESS PORT USER HOST-PUBLIC.BIN|system CLIENT-KEY.BIN|@KEY COMMAND\n"
            "       ssh ADDRESS PORT USER HOST-PUBLIC.BIN|system CLIENT-KEY.BIN|@KEY 'sftp-get|sftp-put LOCAL REMOTE'\n"
            "       ssh trustfile PATH\n");
        return 2;
    }
    struct app_args copy_args;
    bool file_copy = !server && (!strncmp(command, "sftp-get ", 9) || !strncmp(command, "sftp-put ", 9));
    bool upload = command[5] == 'p';
    if (file_copy && (!app_args_parse(command, &copy_args) || copy_args.count != 3)) { return 2; }
    uint8_t identity[64] = {0}, credential[64] = {0};
    if (account_mode) {
        struct uos_credentials self;
        if (strlen(username) >= UOS_ACCOUNT_NAME ||
            uos_call2(UOS_SYS_CREDENTIALS, UOS_CREDENTIAL_INFO, (uintptr_t)&self) || self.uid) {
            uos_puts("ssh: account listener requires administrator ownership\n");
            return 1;
        }
    }
    size_t size = 0;
    uint64_t handle = 0;
    bool have_identity = uos_arg(4, path, sizeof(path)) > 0;
    if (have_identity && server && path[0] == '@') {
        int64_t key = uos_key_find(path + 1);
        have_identity = key > 0 && !uos_key_public((uint64_t)key, identity);
        if (have_identity) { handle = (uint64_t)key; }
    } else if (have_identity && !server && text_equal(path, "system")) {
        unsigned char text[4096];
        have_identity =
            tls_file(known_hosts_path, text, sizeof(text), &size) && ssh_known_hosts(text, size, mode, port, identity);
        if (!have_identity) { uos_puts("ssh: host is absent from a valid known_hosts file\n"); }
    } else {
        have_identity = have_identity && tls_file(path, identity, sizeof(identity), &size) &&
            size == (server ? 32u : 64u) && (server ? p256_scalar_valid(identity) : p256_point_valid(identity));
    }
    uint64_t client_key = 0;
    bool keys = have_identity && uos_arg(5, path, sizeof(path)) > 0;
    if (account_mode && !authorization_path(path)) {
        uos_puts("ssh: account authorization must be under /boot or /data/.ssh\n");
        return 1;
    }
    if (keys && !server && path[0] == '@') {
        int64_t key = uos_key_find(path + 1);
        keys = key > 0 && !uos_key_public((uint64_t)key, credential);
        if (keys) { client_key = (uint64_t)key; }
    } else {
        keys = keys && tls_file(path, credential, sizeof(credential), &size) && size == (server ? 64u : 32u) &&
            (server ? p256_point_valid(credential) : p256_scalar_valid(credential));
    }
    struct ssh_peer *ssh = keys ? calloc(1, sizeof(*ssh)) : NULL;
    int status = 1;
    int64_t listener = ssh && server ? (repeat ? uos_nfd_tcp_listen(port) : uos_tcp_listen((uint16_t)port)) : UOS_ERROR;
    if (listener >= 0) { printf("sshd: listening on port %u\n", port); }
    int64_t end = uos_time_ms() + (int64_t)seconds * 1000;
    uint64_t jobs[2] = {0};
    while (ssh && (!server || listener >= 0)) {
        struct ssh_transport transport = {.tcp.deadline = uos_time_ms() + (int64_t)seconds * 1000, .numbered = repeat};
        struct tls_net *tcp = &transport.tcp;
        int64_t client = UOS_ERROR;
        if (repeat) {
            reap_sessions(jobs, false);
            if (uos_time_ms() >= end) {
                status = 0;
                break;
            }
            if (jobs[0] && jobs[1]) {
                if (uos_sleep_ms(10)) { break; }
                continue;
            }
            struct uos_poll_fd poll = {.fd = (int)listener, .events = UOS_EVENT_READ};
            if (uos_poll(&poll, 1, 100) < 0) { break; }
            client = uos_nfd_tcp_accept((unsigned)listener);
            if (client == UOS_EAGAIN) { continue; }
            if (client >= 0) {
                int64_t child = uos_fork();
                if (child) {
                    (void)uos_nfd_close((unsigned)client);
                    if (child > 0) { jobs[jobs[0] ? 1 : 0] = (uint64_t)child; }
                    continue;
                }
                (void)uos_nfd_close((unsigned)listener);
                listener = UOS_ERROR;
                /* Load the authorization file per session so updates or
                 * removals take effect without restarting the listener. */
                if (!tls_file(path, credential, sizeof(credential), &size) || size != 64 ||
                    !p256_point_valid(credential)) {
                    (void)uos_nfd_close((unsigned)client);
                    (void)uos_call2(UOS_SYS_EXIT, 1, 0);
                    return 1;
                }
            }
        } else if (server) {
            client = accept_client((uint64_t)listener, end);
        }
        if (server && client < 0) {
            status = repeat && client == UOS_EAGAIN ? 0 : 1;
            break;
        }
        if (server && !repeat) {
            (void)uos_tcp_close((uint64_t)listener);
            listener = UOS_ERROR;
        }
        if (!server) {
            struct uos_tcp_peer peer;
            if (tls_net_peer(mode, port_text, &peer) && tls_net_open(tcp, &peer)) { client = (int64_t)tcp->socket; }
        }
        if (client >= 0) {
            status = 1;
            tcp->socket = (uint64_t)client;
            ssh->io = (struct ssh_io){&transport, read_tcp, write_tcp, random_bytes};
            ssh->rekey_after = rekey_bytes;
            ssh->rekey_ms = (uint64_t)rekey_seconds * 1000;
            ssh->clock_ms = ssh_clock;
            struct channel c = {0};
            struct ssh_signer signer = {&handle, identity, keyring_sign_ssh};
            int64_t session_deadline = tcp->deadline;
            int64_t handshake_deadline = uos_time_ms() + 5000;
            if (repeat && handshake_deadline < tcp->deadline) { tcp->deadline = handshake_deadline; }
            bool ok = handle ? ssh_handshake_signer(ssh, &signer) : ssh_handshake(ssh, server, identity);
            if (!ok) {
                uos_puts("ssh: key exchange failed\n");
            } else if (!(client_key
                             ? ssh_authenticate_signer(
                                   ssh, username, &(struct ssh_signer){&client_key, credential, keyring_sign_ssh})
                             : ssh_authenticate(ssh, server, username, credential))) {
                uos_puts("ssh: authentication failed\n");
            } else if (!open_channel(ssh, server, &c)) {
                uos_puts("ssh: session channel rejected\n");
            } else {
                tcp->deadline = session_deadline;
                if (server) {
                    status = !serve_channel(ssh, &transport, &c, account_mode ? username : NULL);
                } else if (file_copy) {
                    status = sftp_copy(
                        ssh, &c, upload, copy_args.bytes + copy_args.offset[1], copy_args.bytes + copy_args.offset[2]);
                } else {
                    status = client_command(ssh, &c, command);
                }
            }
            if (repeat) {
                (void)uos_nfd_tcp_shutdown_write((unsigned)client);
                (void)transport_wait(&transport, UOS_EVENT_FIN_ACK, 1000);
                (void)uos_nfd_close((unsigned)client);
                crypto_wipe(ssh, sizeof(*ssh));
                (void)uos_call2(UOS_SYS_EXIT, (unsigned)status, 0);
                return status;
            }
            (void)uos_tcp_shutdown_write(tcp->socket);
            (void)uos_socket_wait(UOS_EVENT_TCP, tcp->socket, UOS_EVENT_FIN_ACK, 1000);
            tls_net_close(tcp);
        }
        crypto_wipe(ssh, sizeof(*ssh));
        if (!repeat) { break; }
        if (status) { uos_puts("sshd: session failed\n"); }
        status = 0;
    }
    if (listener >= 0) {
        if (repeat) {
            (void)uos_nfd_close((unsigned)listener);
        } else {
            (void)uos_tcp_close((uint64_t)listener);
        }
    }
    reap_sessions(jobs, true);
    free(ssh);
    crypto_wipe(identity, sizeof(identity));
    crypto_wipe(credential, sizeof(credential));
    if (status && server) { uos_puts("sshd: session failed\n"); }
    return status;
}
