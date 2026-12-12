#include "user.h"

int app_main(void)
{
    const char path[]="/data/docs/descriptor";
    int64_t file=uos_open(path,UOS_READ|UOS_WRITE|UOS_CREATE|UOS_TRUNC);
    if (file<0 || uos_open(path,UOS_READ)!=UOS_EBUSY ||
        uos_rename("/data/docs","/data/elsewhere")!=UOS_EBUSY || uos_write_file((uint64_t)file,"a",1)!=1 ||
        uos_seek((uint64_t)file,3,UOS_SEEK_SET)!=3 || uos_write_file((uint64_t)file,"z",1)!=1 ||
        uos_close((uint64_t)file)) { return 1; }
    file=uos_open(path,UOS_WRITE|UOS_APPEND);
    if (file<0 || uos_write_file((uint64_t)file,"!",1)!=1 || uos_close((uint64_t)file) || uos_sync()) { return 2; }
    char bytes[5];
    file=uos_open(path,UOS_READ);
    if (file<0 || uos_read((uint64_t)file,bytes,sizeof(bytes))!=sizeof(bytes) ||
        bytes[0]!='a' || bytes[1] || bytes[2] || bytes[3]!='z' || bytes[4]!='!' ||
        uos_close((uint64_t)file)) { return 3; }
    uos_puts("PASS: RV64 v7 descriptor writes, sparse growth, append and sync.\n");
    return 0;
}
