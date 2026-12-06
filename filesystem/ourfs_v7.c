/* OurFS v7 physical redo journal. All fields use little-endian sectors. */
#include "ourfs_v7.h"
#include "sha256.h"
#include <string.h>

enum { TARGETS=16, SEAL=OURFS_V7_SECTOR-32 };
static const unsigned char magic[8]={'O','U','R','W','A','L','7',1};
static const unsigned char empty[OURFS_V7_SECTOR];

static uint64_t get64(const unsigned char *p)
{
    uint64_t n=0;
    for (unsigned i=0;i<8;++i) { n|=(uint64_t)p[i]<<(8*i); }
    return n;
}
static void put64(unsigned char *p,uint64_t n)
{
    for (unsigned i=0;i<8;++i) { p[i]=(unsigned char)(n>>(8*i)); }
}
static bool same(const unsigned char *a,const unsigned char *b,size_t n)
{
    for (size_t i=0;i<n;++i) { if (a[i]!=b[i]) { return false; } }
    return true;
}
static bool layout_ok(const struct ourfs_v7_journal *log)
{
    if (!log || !log->device || !log->device->read || !log->device->capacity_known) { return false; }
    uint64_t capacity=log->device->sectors;
    if (log->start>capacity || OURFS_V7_LOG_SECTORS>capacity-log->start ||
        !log->home_count || log->home_first>capacity || log->home_count>capacity-log->home_first) { return false; }
    return log->start+OURFS_V7_LOG_SECTORS<=log->home_first || log->home_first+log->home_count<=log->start;
}
static bool destination_ok(const struct ourfs_v7_journal *log,const struct ourfs_v7_edit *edits,unsigned at)
{
    uint64_t lba=edits[at].lba;
    if (lba<log->home_first || lba-log->home_first>=log->home_count) { return false; }
    for (unsigned i=0;i<at;++i) { if (edits[i].lba==lba) { return false; } }
    return true;
}
static void seal(const unsigned char *header,const struct ourfs_v7_edit *edits,unsigned count,unsigned char *digest)
{
    struct sha256 hash;
    sha256_init(&hash);sha256_update(&hash,header,SEAL);
    for (unsigned i=0;i<count;++i) { sha256_update(&hash,edits[i].bytes,OURFS_V7_SECTOR); }
    sha256_final(&hash,digest);
}
static enum fs_result inspect(const struct ourfs_v7_journal *log,struct ourfs_v7_edit *edits,unsigned *count)
{
    unsigned char header[OURFS_V7_SECTOR],digest[32];
    if (block_read(log->device,log->start,header)!=BLOCK_OK) { return FS_IO; }
    if (same(header,empty,sizeof(header))) { *count=0;return FS_OK; }
    uint64_t found=get64(header+8);
    if (!same(header,magic,sizeof(magic)) || !found || found>OURFS_V7_TX_MAX) { return FS_CORRUPT; }
    for (unsigned i=0;i<found;++i) {
        edits[i].lba=get64(header+TARGETS+8*i);
        if (!destination_ok(log,edits,i)) { return FS_CORRUPT; }
        if (block_read(log->device,log->start+1+i,edits[i].bytes)!=BLOCK_OK) { return FS_IO; }
    }
    seal(header,edits,(unsigned)found,digest);
    if (!same(digest,header+SEAL,sizeof(digest))) { return FS_CORRUPT; }
    *count=(unsigned)found;
    return FS_OK;
}
static enum fs_result publish(const struct ourfs_v7_journal *log,const struct ourfs_v7_edit *edits,unsigned count)
{
    for (unsigned i=0;i<count;++i) {
        if (block_write(log->device,edits[i].lba,edits[i].bytes)!=BLOCK_OK) { return FS_IO; }
    }
    if (block_flush(log->device)!=BLOCK_OK || block_write(log->device,log->start,empty)!=BLOCK_OK ||
        block_flush(log->device)!=BLOCK_OK) { return FS_IO; }
    return FS_OK;
}
enum fs_result ourfs_v7_check(const struct ourfs_v7_journal *log,bool *committed)
{
    if (!layout_ok(log) || !committed) { return FS_BAD_ARGUMENT; }
    struct ourfs_v7_edit edits[OURFS_V7_TX_MAX];
    unsigned count;
    enum fs_result result=inspect(log,edits,&count);
    if (result==FS_OK) { *committed=count!=0; }
    return result;
}
enum fs_result ourfs_v7_replay(const struct ourfs_v7_journal *log)
{
    if (!layout_ok(log)) { return FS_BAD_ARGUMENT; }
    if (!log->device->write || !log->device->flush) { return FS_READ_ONLY; }
    struct ourfs_v7_edit edits[OURFS_V7_TX_MAX];
    unsigned count;
    enum fs_result result=inspect(log,edits,&count);
    return result==FS_OK && count ? publish(log,edits,count) : result;
}
enum fs_result ourfs_v7_commit(const struct ourfs_v7_journal *log,const struct ourfs_v7_edit *edits,unsigned count)
{
    if (!layout_ok(log) || !edits || !count || count>OURFS_V7_TX_MAX) { return FS_BAD_ARGUMENT; }
    if (!log->device->write || !log->device->flush) { return FS_READ_ONLY; }
    for (unsigned i=0;i<count;++i) {
        if (!destination_ok(log,edits,i)) { return FS_BAD_ARGUMENT; }
    }
    unsigned char header[OURFS_V7_SECTOR];
    if (block_read(log->device,log->start,header)!=BLOCK_OK) { return FS_IO; }
    if (!same(header,empty,sizeof(header))) { return FS_BUSY; }
    memcpy(header,magic,sizeof(magic));put64(header+8,count);
    for (unsigned i=0;i<count;++i) {
        put64(header+TARGETS+8*i,edits[i].lba);
        if (block_write(log->device,log->start+1+i,edits[i].bytes)!=BLOCK_OK) { return FS_IO; }
    }
    seal(header,edits,count,header+SEAL);
    if (block_flush(log->device)!=BLOCK_OK || block_write(log->device,log->start,header)!=BLOCK_OK ||
        block_flush(log->device)!=BLOCK_OK) { return FS_IO; }
    return publish(log,edits,count);
}
