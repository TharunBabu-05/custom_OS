#include "user.h"
#include <zlib.h>

int app_main(void)
{
    static const unsigned char fixture[]="OurOS upstream zlib persistent fixture\n";
    unsigned char compressed[128];
    uLongf bytes=sizeof(compressed);
    if (compress2(compressed,&bytes,fixture,sizeof(fixture)-1,Z_BEST_COMPRESSION)!=Z_OK) { return 1; }
    int64_t file=uos_nfd_open("/data/zlib-fixture.z",UOS_WRITE|UOS_CREATE|UOS_TRUNC);
    if (file<0) { return 2; }
    int64_t written=uos_nfd_write((unsigned)file,compressed,bytes);
    if (uos_nfd_close((unsigned)file) || written!=(int64_t)bytes || uos_sync()) { return 3; }
    return 0;
}
