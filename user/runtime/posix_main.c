#include "libc.h"
#include "user.h"
#include <unistd.h>

extern int main(int, char **);
char **environ;

int app_main(void)
{
    int64_t count = uos_argc();
    if (count < 1 || count > APP_ARG_LIMIT) { return 126; }
    char packed[APP_ARG_BYTES], *argv[APP_ARG_LIMIT + 1] = {0};
    size_t used = 0;
    for (unsigned i = 0; i < (unsigned)count; ++i) {
        argv[i] = packed + used;
        int64_t bytes = uos_arg(i, argv[i], sizeof(packed) - used);
        if (bytes < 0) { return 126; }
        used += (size_t)bytes + 1;
    }
    char pairs[APP_ENV_LIMIT][APP_ENV_NAME_BYTES + APP_ENV_VALUE_BYTES], *env[APP_ENV_LIMIT + 1] = {0};
    for (unsigned i = 0; i < APP_ENV_LIMIT; ++i) {
        struct app_env_entry row;
        if (uos_env_entry(i, &row) <= 0) { break; }
        env[i] = pairs[i];
        size_t name = strlen(row.name);
        memcpy(env[i], row.name, name);
        env[i][name] = '=';
        (void)strlcpy(env[i] + name + 1, row.value, sizeof(pairs[i]) - name - 1);
    }
    environ = env;
    exit(main((int)count, argv));
}
