/* sum [-r | -s] [FILE...] (task 663): the BSD checksum and 1024-byte
 * blocks (default, -r) or the System V checksum and 512-byte blocks (-s). */
#include "checksums_app.h"

int app_main(void)
{
    int64_t argc = uos_argc();
    unsigned at = 1;
    bool sysv = false;
    char name[256];
    if (argc > 1 && uos_arg(1, name, sizeof(name)) == 2 && name[0] == '-' && (name[1] == 'r' || name[1] == 's')) {
        sysv = name[1] == 's';
        at = 2;
    }
    int result = 0;
    bool named = argc - at > 1;
    for (unsigned arg = at < argc ? at : 0; arg < (at < argc ? (unsigned)argc : 1u); ++arg) {
        struct ck_state s;
        if (arg && uos_arg(arg, name, sizeof(name)) <= 0) { return 2; }
        if (!ck_file(arg, &s)) {
            printf("sum: %s: cannot read\n", arg ? name : "-");
            result = 1;
            continue;
        }
        unsigned long long blocks = (s.length + (sysv ? 511 : 1023)) / (sysv ? 512 : 1024);
        if (sysv) {
            printf("%u %llu", ck_sysv(&s), blocks);
        } else {
            printf("%05u %5llu", ck_bsd(&s), blocks);
        }
        printf(named ? " %s\n" : "\n", name);
    }
    return result;
}
