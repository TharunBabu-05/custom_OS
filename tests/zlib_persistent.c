#include "user.h"
#include <zlib.h>

int app_main(void)
{
    static const unsigned char fixture[] = "OurOS upstream zlib persistent fixture\n";
    unsigned char compressed[128];
    uLongf bytes = sizeof(compressed);
    if (compress2(compressed, &bytes, fixture, sizeof(fixture) - 1, Z_BEST_COMPRESSION) != Z_OK) { return 1; }
    if (uos_replace("/data/zlib-fixture.z", compressed, bytes) != (int64_t)bytes || uos_sync()) { return 3; }
    return 0;
}
