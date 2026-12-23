#include "user.h"
#include "libc.h"

int app_main(void)
{
    char config[32];
    int64_t fd = uos_open("/data/sdk-config", UOS_READ);
    if (fd < 0) { return 1; }
    int64_t bytes = uos_read((uint64_t)fd, config, sizeof(config) - 1);
    if (uos_close((uint64_t)fd) || bytes != 12) { return 1; }
    config[bytes] = 0;
    if (strcmp(config, "shared-value") || uos_replace("/data/sdk-result", config, (size_t)bytes) != bytes ||
        uos_sync()) {
        return 1;
    }
    puts("PASS: shared service configuration");
    return 0;
}
