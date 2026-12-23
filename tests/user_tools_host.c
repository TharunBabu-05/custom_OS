#include "dir_walk.h"
#include "text_io.h"
#include "host_assert.h"
#include <string.h>

static unsigned entries, visits, fail_after;
static unsigned char output[1024];
static size_t used;
static bool malformed;

int64_t uos_call(unsigned number, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    (void)e;
    (void)f;
    switch (number) {
        case UOS_SYS_STAT: {
            struct uos_entry *entry = (void *)(uintptr_t)c;
            *entry = (struct uos_entry){.type = UOS_DIRECTORY};
            return 0;
        }
        case UOS_SYS_READDIR: {
            struct uos_entry *entry = (void *)(uintptr_t)d;
            if (c >= entries) { return 0; }
            *entry = (struct uos_entry){.type = UOS_FILE};
            if (malformed) {
                memset(entry->name, 'x', sizeof(entry->name));
            } else {
                snprintf(entry->name, sizeof(entry->name), "file-%u", (unsigned)c);
            }
            return 1;
        }
        case UOS_SYS_WRITE: {
            if (fail_after && used >= fail_after) { return UOS_ERROR; }
            size_t n = b > 7 ? 7 : (size_t)b;
            assert(n <= sizeof(output) - used);
            memcpy(output + used, (void *)(uintptr_t)a, n);
            used += n;
            return (int64_t)n;
        }
        default: return UOS_ERROR;
    }
}

static bool visit(const char *path, const char *name, const struct uos_entry *entry, void *context)
{
    (void)name;
    (void)entry;
    (void)context;
    assert(!strncmp(path, "/tmp/root", 9));
    ++visits;
    return true;
}

int main(void)
{
    char path[DIR_WALK_PATH_BYTES] = "/tmp/root/";
    entries = 1024;
    assert(dir_walk(path, visit, NULL) == DIR_WALK_OK && visits == 1025);
    assert(!strcmp(path, "/tmp/root/"));
    entries = 1025;
    visits = 0;
    assert(dir_walk(path, visit, NULL) == DIR_WALK_LIMIT && visits == 1025);
    assert(!strcmp(path, "/tmp/root/"));
    malformed = true;
    visits = 0;
    assert(dir_walk(path, visit, NULL) == DIR_WALK_READ && visits == 1);
    assert(!strcmp(path, "/tmp/root/"));
    memset(path, 'x', sizeof(path));
    assert(dir_walk(path, visit, NULL) == DIR_WALK_LIMIT);
    unsigned char payload[600];
    for (unsigned i = 0; i < sizeof(payload); ++i) { payload[i] = (unsigned char)i; }
    assert(text_write(payload, sizeof(payload)) && used == sizeof(payload));
    assert(!memcmp(output, payload, sizeof(payload)));
    used = 0;
    fail_after = 14;
    assert(!text_write(payload, sizeof(payload)) && used == 14);
    puts("PASS: directory traversal limits, preserved inputs and short-write completion.");
}
