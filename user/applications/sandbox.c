/* sandbox: run a program with pledge-style promises and unveiled paths
 * (task 577). Each -u PATH:RIGHTS (rights from r w c x) unveils a path;
 * the list is locked before the program starts. -p names the promise
 * groups the program keeps once it is running (see pledge.h). */
#include "pledge.h"
#include "text_io.h"
#include "user.h"
#include <stdio.h>

static unsigned rights_of(const char *text)
{
    unsigned rights = 0;
    for (; *text; ++text) {
        switch (*text) {
            case 'r': rights |= UOS_UNVEIL_READ; break;
            case 'w': rights |= UOS_UNVEIL_WRITE; break;
            case 'c': rights |= UOS_UNVEIL_CREATE; break;
            case 'x': rights |= UOS_UNVEIL_EXEC; break;
            default: return 0;
        }
    }
    return rights;
}

static int usage(void)
{
    uos_puts("Usage: sandbox [-p PROMISES] [-u PATH:RIGHTS]... /PROGRAM.ELF [ARGS...]\n");
    return 2;
}

int app_main(void)
{
    char word[256], promises[128] = "";
    bool pledged = false, unveiled = false;
    unsigned argc = (unsigned)uos_argc(), i = 1;
    for (; i < argc; ++i) {
        if (uos_arg(i, word, sizeof(word)) <= 0) { return usage(); }
        if (word[0] != '-') { break; }
        if (i + 1 == argc) { return usage(); }
        if (text_equal(word, "-p")) {
            if (uos_arg(++i, promises, sizeof(promises)) < 0) { return usage(); }
            pledged = true;
        } else if (text_equal(word, "-u")) {
            if (uos_arg(++i, word, sizeof(word)) <= 0) { return usage(); }
            char *colon = NULL;
            for (char *c = word; *c; ++c) {
                if (*c == ':') { colon = c; }
            }
            unsigned rights = colon ? rights_of(colon + 1) : 0;
            if (!colon || !rights) { return usage(); }
            *colon = 0;
            int64_t r = uos_unveil(word, rights);
            if (r) {
                printf("sandbox: unveil %s refused (%lld)\n", word, (long long)r);
                return 125;
            }
            unveiled = true;
        } else {
            return usage();
        }
    }
    if (i == argc || argc - i > APP_ARG_LIMIT) { return usage(); }
    struct app_args args = {0};
    for (; i < argc; ++i) {
        size_t room = sizeof(args.bytes) - args.used;
        int64_t n = uos_arg(i, args.bytes + args.used, room);
        if (n < 0 || (size_t)n >= room || (!args.count && args.bytes[0] != '/')) { return usage(); }
        args.offset[args.count++] = args.used;
        args.used += (unsigned)n + 1;
    }
    if (unveiled && uos_unveil_lock()) {
        uos_puts("sandbox: unveil lock refused\n");
        return 125;
    }
    if (pledged) {
        int64_t r = uos_pledge(promises, true);
        if (r) {
            printf("sandbox: pledge %s refused (%lld)\n", promises, (long long)r);
            return 125;
        }
    }
    int64_t r = uos_exec(&args);
    printf("sandbox: could not start %s (%lld)\n", args.bytes, (long long)r);
    return 126;
}
