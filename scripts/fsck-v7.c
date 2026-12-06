#include "ourfs_v7.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <io.h>

static bool number(const char *text,uint64_t *result)
{
    if (*text<'0' || *text>'9') { return false; }
    char *end;
    errno=0;
    unsigned long long value=strtoull(text,&end,10);
    if (errno || *end) { return false; }
    *result=value;return true;
}
static bool seek(FILE *file,uint64_t lba)
{ return lba<=INT64_MAX/OURFS_V7_SECTOR && !_fseeki64(file,(int64_t)lba*OURFS_V7_SECTOR,SEEK_SET); }
static enum block_result read_sector(void *file,uint64_t lba,unsigned char *bytes)
{ return seek(file,lba) && fread(bytes,1,OURFS_V7_SECTOR,file)==OURFS_V7_SECTOR ? BLOCK_OK : BLOCK_IO; }
static enum block_result write_sector(void *file,uint64_t lba,const unsigned char *bytes)
{ return seek(file,lba) && fwrite(bytes,1,OURFS_V7_SECTOR,file)==OURFS_V7_SECTOR ? BLOCK_OK : BLOCK_IO; }
static enum block_result sync_file(void *file)
{ return !fflush(file) && !_commit(_fileno(file)) ? BLOCK_OK : BLOCK_IO; }

int main(int argc,char **argv)
{
    bool replay=argc==6 && !strcmp(argv[5],"--replay");
    struct ourfs_v7_journal log={0};
    if ((argc!=5 && !replay) || !number(argv[2],&log.start) ||
        !number(argv[3],&log.home_first) || !number(argv[4],&log.home_count)) {
        fputs("Usage: fsck-v7 IMAGE JOURNAL_LBA HOME_FIRST_LBA HOME_SECTORS [--replay]\n",stderr);
        return 2;
    }
    struct _stat64 info;
    if (_stat64(argv[1],&info) || (info.st_mode&_S_IFMT)!=_S_IFREG ||
        info.st_size<=0 || info.st_size%OURFS_V7_SECTOR) {
        fputs("fsck-v7: expected a regular sector-aligned image file\n",stderr);
        return 1;
    }
    FILE *image=fopen(argv[1],replay ? "r+b" : "rb");
    if (!image) { perror("fsck-v7");return 1; }
    if (_fstat64(_fileno(image),&info) || (info.st_mode&_S_IFMT)!=_S_IFREG ||
        info.st_size<=0 || info.st_size%OURFS_V7_SECTOR) {
        fclose(image);return 1;
    }
    struct block_device device={
        .sectors=(uint64_t)info.st_size/OURFS_V7_SECTOR,.capacity_known=true,.context=image,
        .read=read_sector,.write=replay ? write_sector : NULL,.flush=replay ? sync_file : NULL
    };
    log.device=&device;
    bool committed=false;
    enum fs_result result=ourfs_v7_check(&log,&committed);
    if (result==FS_OK && committed && replay) { result=ourfs_v7_replay(&log); }
    int closed=fclose(image);
    if (result!=FS_OK || closed) {
        fprintf(stderr,"fsck-v7: %s\n",result==FS_CORRUPT ? "corrupt redo record" : "journal geometry or I/O failure");
        return 1;
    }
    puts(committed ? (replay ? "Journal replayed and cleared." : "Valid committed redo record.") : "Journal empty.");
    return 0;
}
