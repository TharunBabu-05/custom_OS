#include "native_dev.h"
#include "sha256.h"

enum { RULES = 48, PREREQS = 16, RECIPES = 8, MAX_JOBS = 3 };
enum stage { NEW, NEEDED, RUNNING, DONE };
struct rule {
    char *name, *dep[PREREQS], *recipe[RECIPES];
    unsigned deps, recipes, current;
    uint64_t pid;
    enum stage state;
    bool declared, phony, visiting, changed;
    unsigned char inputs[32], key[32];
};
struct saved_rule {
    unsigned char key[32], inputs[32];
};
struct build_state {
    char magic[8];
    struct saved_rule entries[RULES];
};
struct build {
    struct rule rules[RULES];
    unsigned count, first, jobs;
    char state_path[DEV_PATH];
    struct build_state saved, next;
};

static void digest(const void *data, size_t bytes, unsigned char out[32])
{
    struct sha256 sum;
    sha256_init(&sum);
    sha256_update(&sum, data, bytes);
    sha256_final(&sum, out);
}

static int find_rule(const struct build *b, const char *name)
{
    for (unsigned i = 0; i < b->count; ++i) {
        if (!strcmp(b->rules[i].name, name)) { return (int)i; }
    }
    return -1;
}

static struct rule *find_or_add(struct build *b, char *name)
{
    int found = find_rule(b, name);
    if (found >= 0) { return &b->rules[found]; }
    if (b->count == RULES) { return NULL; }
    struct rule *r = &b->rules[b->count++];
    r->name = name;
    digest(name, strlen(name), r->key);
    return r;
}

static char *word(char **at)
{
    char *p = *at + strspn(*at, " \t\r");
    if (!*p) {
        *at = p;
        return NULL;
    }
    char *end = p + strcspn(p, " \t\r");
    if (*end) { *end++ = 0; }
    *at = end;
    return p;
}

static bool parse_rule(struct build *b, char *line, struct rule **current)
{
    char *comment = strchr(line, '#');
    if (comment) { *comment = 0; }
    line += strspn(line, " \t\r");
    if (!*line) { return true; }
    char *colon = strchr(line, ':');
    if (!colon) { return false; }
    *colon++ = 0;
    char *name = word(&line);
    if (!name || word(&line)) { return false; }
    if (!strcmp(name, ".PHONY")) {
        while ((name = word(&colon))) {
            struct rule *r = find_or_add(b, name);
            if (!r) { return false; }
            r->phony = true;
        }
        *current = NULL;
        return true;
    }
    struct rule *r = find_or_add(b, name);
    if (!r || r->declared) { return false; }
    r->declared = true;
    if (b->first == RULES) { b->first = (unsigned)(r - b->rules); }
    char *dep;
    while ((dep = word(&colon))) {
        if (r->deps == PREREQS) { return false; }
        r->dep[r->deps++] = dep;
    }
    *current = r;
    return true;
}

static bool parse(struct build *b, char *source)
{
    struct rule *r = NULL;
    unsigned line = 0;
    for (char *p = source; *p;) {
        ++line;
        char *end = strchr(p, '\n');
        if (end) { *end++ = 0; }
        size_t length = strlen(p);
        if (length && p[length - 1] == '\r') { p[--length] = 0; }
        bool ok;
        if (*p == '\t') {
            ok = r && r->recipes < RECIPES && length > 1 && length <= 128;
            if (ok) { r->recipe[r->recipes++] = p + 1; }
        } else {
            ok = parse_rule(b, p, &r);
        }
        if (!ok) {
            printf("umake: invalid rule or recipe on line %u\n", line);
            return false;
        }
        if (!end) { break; }
        p = end;
    }
    return b->first != RULES;
}

static bool select_rule(struct build *b, struct rule *r)
{
    if (r->visiting) {
        printf("umake: dependency cycle at %s\n", r->name);
        return false;
    }
    if (r->state != NEW) { return true; }
    r->visiting = true;
    for (unsigned i = 0; i < r->deps; ++i) {
        int dep = find_rule(b, r->dep[i]);
        if (dep >= 0 && !select_rule(b, &b->rules[dep])) { return false; }
    }
    r->visiting = false;
    r->state = NEEDED;
    return true;
}

static bool metadata(const char *path, struct uos_file_metadata *info)
{ return uos_vfs_control(UOS_VFS_STAT, path, (uintptr_t)info, 0) == 0; }

static bool file_hash(struct sha256 *hash, const char *path)
{
    int64_t fd = uos_open(path, UOS_READ);
    if (fd < 0) { return false; }
    unsigned char chunk[512];
    int64_t n;
    while ((n = uos_read(fd, chunk, sizeof(chunk))) > 0) { sha256_update(hash, chunk, (size_t)n); }
    return uos_close(fd) == 0 && n == 0;
}

static bool ready(const struct build *b, const struct rule *r)
{
    for (unsigned i = 0; i < r->deps; ++i) {
        int dep = find_rule(b, r->dep[i]);
        if (dep >= 0 && b->rules[dep].state != DONE) { return false; }
    }
    return true;
}

static bool fingerprint(const struct build *b, struct rule *r, bool *dirty)
{
    struct sha256 sum;
    struct uos_file_metadata target, dep;
    bool exists = metadata(r->name, &target);
    *dirty = r->phony || !exists;
    sha256_init(&sum);
    for (unsigned i = 0; i < r->recipes; ++i) { sha256_update(&sum, r->recipe[i], strlen(r->recipe[i]) + 1); }
    for (unsigned i = 0; i < r->deps; ++i) {
        const char *path = r->dep[i];
        int index = find_rule(b, path);
        sha256_update(&sum, path, strlen(path) + 1);
        if (index >= 0 && b->rules[index].changed) { *dirty = true; }
        if (index >= 0 && (b->rules[index].phony || !b->rules[index].recipes) && !metadata(path, &dep)) {
            sha256_update(&sum, b->rules[index].inputs, 32);
            continue;
        }
        if (!metadata(path, &dep)) {
            printf("umake: missing prerequisite %s\n", path);
            return false;
        }
        if (exists && dep.modified > target.modified) { *dirty = true; }
        struct sha256 content;
        unsigned char hash[32];
        sha256_init(&content);
        if (!file_hash(&content, path)) {
            printf("umake: cannot read prerequisite %s\n", path);
            return false;
        }
        sha256_final(&content, hash);
        sha256_update(&sum, hash, sizeof(hash));
    }
    sha256_final(&sum, r->inputs);
    for (unsigned i = 0; i < RULES; ++i) {
        const struct saved_rule *s = &b->saved.entries[i];
        if (!memcmp(s->key, r->key, 32) && !memcmp(s->inputs, r->inputs, 32)) { return true; }
    }
    *dirty = true;
    return true;
}

static bool start_recipe(struct rule *r)
{
    struct app_args args = {0};
    const char *command = r->recipe[r->current];
    bool quiet = *command == '@';
    if (quiet) { ++command; }
    if (!quiet) { printf("umake: %s\n", command); }
    if (!dev_args_add(&args, "/boot/SHELL.ELF") || !dev_args_add(&args, "-c") || !dev_args_add(&args, command)) {
        return false;
    }
    int64_t pid = uos_spawn_ex(&args, 60, NULL, UOS_SPAWN_INHERIT_STREAMS);
    if (pid < 0) {
        printf("umake: could not start %s\n", r->name);
        return false;
    }
    r->pid = (uint64_t)pid;
    r->state = RUNNING;
    return true;
}

static void finish(struct build *b, struct rule *r)
{
    r->state = DONE;
    struct saved_rule *save = &b->next.entries[r - b->rules];
    memcpy(save->key, r->key, 32);
    memcpy(save->inputs, r->inputs, 32);
}

static bool reap(struct build *b, unsigned *running, bool *progress)
{
    for (unsigned i = 0; i < b->count; ++i) {
        struct rule *r = &b->rules[i];
        if (r->state != RUNNING) { continue; }
        struct uos_child_info info;
        if (uos_child_poll(r->pid, &info)) { return false; }
        if (!info.finished) { continue; }
        int64_t status = uos_wait(r->pid);
        r->pid = 0;
        if (status) {
            printf("umake: recipe for %s exited %lld\n", r->name, (long long)status);
            return false;
        }
        *progress = true;
        if (++r->current < r->recipes) {
            if (!start_recipe(r)) { return false; }
        } else {
            struct uos_file_metadata info;
            if (!r->phony && !metadata(r->name, &info)) {
                printf("umake: recipe did not produce %s\n", r->name);
                return false;
            }
            r->changed = true;
            --*running;
            finish(b, r);
        }
    }
    return true;
}

static bool run_build(struct build *b)
{
    unsigned running = 0, peak = 0;
    for (;;) {
        bool progress = false;
        if (!reap(b, &running, &progress)) { return false; }
        unsigned needed = 0;
        for (unsigned i = 0; i < b->count; ++i) {
            struct rule *r = &b->rules[i];
            if (r->state != NEEDED) { continue; }
            ++needed;
            if (running >= b->jobs || !ready(b, r)) { continue; }
            bool dirty;
            if (!fingerprint(b, r, &dirty)) { return false; }
            progress = true;
            if (dirty && r->recipes) {
                if (!start_recipe(r)) { return false; }
                if (++running > peak) { peak = running; }
            } else {
                r->changed = r->phony;
                for (unsigned d = 0; d < r->deps; ++d) {
                    int dependency = find_rule(b, r->dep[d]);
                    if (!r->recipes && dependency >= 0 && b->rules[dependency].changed) { r->changed = true; }
                }
                finish(b, r);
            }
        }
        if (!needed && !running) {
            printf("umake: complete, peak jobs=%u\n", peak);
            return true;
        }
        if (!progress && (!running || uos_sleep_ms(10) < 0)) { return false; }
    }
}

int app_main(void)
{
    char source[DEV_PATH] = "Makefile", target[DEV_PATH] = "", arg[DEV_PATH];
    static struct build b;
    b.first = RULES;
    b.jobs = 1;
    for (unsigned i = 1; i < uos_argc(); ++i) {
        if (uos_arg(i, arg, sizeof(arg)) <= 0) { return 2; }
        if (!strcmp(arg, "-f")) {
            if (++i >= uos_argc() || uos_arg(i, source, sizeof(source)) <= 0) { return 2; }
        } else if (!strcmp(arg, "-j")) {
            if (++i >= uos_argc() || uos_arg(i, arg, sizeof(arg)) <= 0 || !app_args_uint(arg, MAX_JOBS, &b.jobs) ||
                !b.jobs) {
                return 2;
            }
        } else if (!target[0]) {
            (void)strlcpy(target, arg, sizeof(target));
        } else {
            uos_puts("Usage: umake [-f MAKEFILE] [-j JOBS] [TARGET]\n");
            return 2;
        }
    }
    int n = snprintf(b.state_path, sizeof(b.state_path), "%s.umake", source);
    if (n < 0 || (size_t)n >= sizeof(b.state_path)) { return 2; }
    size_t size;
    char *makefile = dev_source(source, 16384, &size);
    if (!makefile) {
        uos_puts("umake: cannot read build file\n");
        return 1;
    }
    memcpy(b.next.magic, "UMAKE1", 7);
    struct uos_file_metadata state_info;
    bool have_state = metadata(b.state_path, &state_info);
    bool valid_state = !have_state ||
        (dev_read(b.state_path, &b.saved, sizeof(b.saved), &size) && size == sizeof(b.saved) &&
         !memcmp(b.saved.magic, b.next.magic, sizeof(b.saved.magic)));
    if (!valid_state) {
        uos_puts("umake: refusing to replace unrecognized state file\n");
        free(makefile);
        return 1;
    }
    if (have_state) { b.next = b.saved; }
    bool ok = parse(&b, makefile);
    if (ok) {
        int root = target[0] ? find_rule(&b, target) : (int)b.first;
        if (root < 0) {
            printf("umake: unknown target %s\n", target);
            ok = false;
        } else {
            ok = select_rule(&b, &b.rules[root]) && run_build(&b);
        }
    }
    if (ok && memcmp(&b.saved, &b.next, sizeof(b.next)) &&
        uos_replace(b.state_path, &b.next, sizeof(b.next)) != (int64_t)sizeof(b.next)) {
        uos_puts("umake: could not publish build state\n");
        ok = false;
    }
    for (unsigned i = 0; i < b.count; ++i) {
        if (!b.rules[i].pid) { continue; }
        (void)uos_child_cancel(b.rules[i].pid);
        (void)uos_wait(b.rules[i].pid);
    }
    free(makefile);
    return ok ? 0 : 1;
}
