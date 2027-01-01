/* xargs [-0] [-n N] [-I REPLACE] [COMMAND [ARGUMENT...]] (task 624).
 *
 * Reads items from standard input (POSIX words, NUL-terminated items with
 * -0, or one line per run with -I) and runs COMMAND (default echo) with
 * them, as many per run as -n allows and the 8-argument, 512-byte argument
 * block of OurOS holds. COMMAND without a "/" is /boot/NAME.ELF. Each run
 * may take 30 seconds. OurOS does not let a pipeline stage start programs,
 * so xargs reads a redirected file: xargs COMMAND < FILE. Exit status: 0;
 * 123 when a run exited 1-125; 124 when one exited 255; 126 when COMMAND
 * could not be started; 127 when it does not exist. */
#include "file_input.h"
#include "libc.h"
#include "shutil.h"

struct input {
    unsigned char buffer[512];
    size_t at, used;
    bool done;
};

static int next_byte(void *context)
{
    struct input *in = context;
    if (in->at == in->used) {
        if (in->done) { return -1; }
        int64_t n = file_input_read(0, in->buffer, sizeof(in->buffer));
        if (n <= 0) {
            in->done = true;
            return -1;
        }
        in->at = 0;
        in->used = (size_t)n;
    }
    return in->buffer[in->at++];
}

static bool add(struct app_args *a, const char *word)
{
    size_t n = strlen(word) + 1;
    if (a->count == APP_ARG_LIMIT || n > APP_ARG_BYTES - a->used) { return false; }
    a->offset[a->count++] = a->used;
    memcpy(a->bytes + a->used, word, n);
    a->used += (unsigned)n;
    return true;
}

/* Copies word with each occurrence of pattern replaced by item. */
static bool replaced(char *out, size_t capacity, const char *word, const char *pattern, const char *item)
{
    size_t p = strlen(pattern), n = 0;
    while (*word) {
        const char *piece = word;
        size_t bytes = 1;
        if (p && !strncmp(word, pattern, p)) {
            piece = item;
            bytes = strlen(item);
            word += p;
        } else {
            ++word;
        }
        if (bytes >= capacity - n) { return false; }
        memcpy(out + n, piece, bytes);
        n += bytes;
    }
    out[n] = 0;
    return true;
}

static int run(const struct app_args *a)
{
    int64_t pid = uos_spawn(a, 30);
    if (pid < 0) {
        int64_t probe = uos_open(a->bytes, UOS_READ);
        if (probe < 0) {
            printf("xargs: %s: no such program\n", a->bytes);
            return 127;
        }
        (void)uos_close((uint64_t)probe);
        /* OurOS does not let a pipeline stage start programs. */
        printf(
            "xargs: %s: cannot start it here; a pipeline stage cannot start programs, so use xargs ... < FILE\n",
            a->bytes);
        return 126;
    }
    int64_t status = uos_wait((uint64_t)pid);
    if (status == 255) { return 124; }
    return status > 0 && status <= 125 ? 123 : status < 0 ? 125 : 0;
}

static int usage(void)
{
    uos_puts("Usage: xargs [-0] [-n N] [-I REPLACE] [COMMAND [ARGUMENT...]]\n");
    return 1;
}

int app_main(void)
{
    int64_t argc = uos_argc();
    unsigned at = 1, per_run = APP_ARG_LIMIT;
    enum shutil_xargs_mode mode = XARGS_WORDS;
    static char replace[64], words[APP_ARG_LIMIT][APP_ARG_BYTES], path[256];
    bool replacing = false;
    char arg[16];
    for (; at < argc; ++at) {
        int64_t n = uos_arg(at, arg, sizeof(arg));
        if (n < 2 || arg[0] != '-') { break; }
        if (!strcmp(arg, "-0")) {
            mode = XARGS_NUL;
        } else if (!strcmp(arg, "-n") && at + 1 < argc) {
            if (uos_arg(++at, arg, sizeof(arg)) <= 0 || !app_args_uint(arg, APP_ARG_LIMIT, &per_run) || !per_run) {
                return usage();
            }
        } else if (!strcmp(arg, "-I") && at + 1 < argc) {
            if (uos_arg(++at, replace, sizeof(replace)) <= 0) { return usage(); }
            replacing = true;
            mode = XARGS_LINES;
        } else if (!strcmp(arg, "--")) {
            ++at;
            break;
        } else {
            return usage();
        }
    }
    unsigned initial = 0;
    if (at < argc) {
        if (uos_arg(at++, path, sizeof(path)) <= 0) { return usage(); }
    } else {
        strlcpy(path, "echo", sizeof(path));
    }
    for (; at < argc; ++at) {
        if (initial == APP_ARG_LIMIT - 1 || uos_arg(at, words[initial], sizeof(words[0])) < 0) { return usage(); }
        ++initial;
    }
    char command[288];
    if (strchr(path, '/')) {
        strlcpy(command, path, sizeof(command));
    } else {
        size_t n = 0;
        for (const char *p = "/boot/"; *p; ++p) { command[n++] = *p; }
        for (const char *p = path; *p && n < sizeof(command) - 5; ++p) { command[n++] = (char)toupper(*p); }
        memcpy(command + n, ".ELF", 5);
    }
    struct input in = {0};
    static char item[APP_ARG_BYTES];
    int result = 0, got;
    struct app_args a;
    bool pending = false;
    unsigned items = 0;
    for (;;) {
        got = shutil_xargs_next(mode, next_byte, &in, item, sizeof(item));
        if (got < 0) {
            uos_puts("xargs: unterminated quote or item too long\n");
            return 1;
        }
        if (got == 0) { break; }
        if (replacing) {
            memset(&a, 0, sizeof(a));
            if (!add(&a, command)) { return usage(); }
            for (unsigned i = 0; i < initial; ++i) {
                static char expanded[APP_ARG_BYTES];
                if (!replaced(expanded, sizeof(expanded), words[i], replace, item) || !add(&a, expanded)) {
                    uos_puts("xargs: command line too long\n");
                    return 1;
                }
            }
            int status = run(&a);
            if (status > result) { result = status; }
            if (status >= 126) { return status; }
            continue;
        }
        if (pending && (items == per_run || !add(&a, item))) {
            int status = run(&a);
            if (status > result) { result = status; }
            if (status >= 126) { return status; }
            pending = false;
        }
        if (!pending) {
            memset(&a, 0, sizeof(a));
            bool ok = add(&a, command);
            for (unsigned i = 0; ok && i < initial; ++i) { ok = add(&a, words[i]); }
            if (!ok || !add(&a, item)) {
                uos_puts("xargs: command line too long\n");
                return 1;
            }
            pending = true;
            items = 1;
        } else {
            ++items;
        }
    }
    if (pending || (!replacing && !items)) {
        if (!pending) {
            memset(&a, 0, sizeof(a));
            bool ok = add(&a, command);
            for (unsigned i = 0; ok && i < initial; ++i) { ok = add(&a, words[i]); }
            if (!ok) { return usage(); }
        }
        int status = run(&a);
        if (status > result) { result = status; }
    }
    return result;
}
