/* cksum [FILE...] (task 663): the POSIX CRC, the length and the name. */
#include "checksums_app.h"

int app_main(void)
{
    int64_t argc = uos_argc();
    int result = 0;
    char name[256];
    for (unsigned arg = argc > 1 ? 1 : 0; arg < (argc > 1 ? (unsigned)argc : 1u); ++arg) {
        struct ck_state s;
        if (arg && uos_arg(arg, name, sizeof(name)) <= 0) { return 2; }
        if (!ck_file(arg, &s)) {
            printf("cksum: %s: cannot read\n", arg ? name : "-");
            result = 1;
            continue;
        }
        if (arg) {
            printf("%u %llu %s\n", ck_posix(&s), (unsigned long long)s.length, name);
        } else {
            printf("%u %llu\n", ck_posix(&s), (unsigned long long)s.length);
        }
    }
    return result;
}
