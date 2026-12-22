enum { TARGETS=16, SEAL=OURFS_V7_SECTOR-32 };
static const unsigned char magic[8]={'O','U','R','W','A','L','7',1};

struct record {
    unsigned count;
    struct { uint64_t lba;unsigned char digest[32]; } sector[OURFS_V7_TX_MAX];
};
_Static_assert(TARGETS+OURFS_V7_TX_MAX*8<=SEAL,"WAL header target array");

static unsigned reservation(const struct ourfs_v7_journal *log)
{ return log->log_sectors ? log->log_sectors : OURFS_V7_LOG_SECTORS; }

static bool layout_ok(const struct ourfs_v7_journal *log)
{
    if (!log || !log->device || !log->device->read || !log->device->capacity_known) { return false; }
    uint64_t capacity=log->device->sectors;
    unsigned sectors=reservation(log);
    if (sectors<2 || sectors>OURFS_V7_TX_MAX+1 || log->start>capacity || sectors>capacity-log->start ||
        !log->home_count || log->home_first>capacity || log->home_count>capacity-log->home_first) { return false; }
    return log->start+sectors<=log->home_first || log->home_first+log->home_count<=log->start;
}
static bool in_home(const struct ourfs_v7_journal *log,uint64_t lba)
{ return lba>=log->home_first && lba-log->home_first<log->home_count; }

static bool interrupted(const struct ourfs_v7_journal *log,enum ourfs_v7_transition transition,unsigned sector)
{ return log->interrupt && log->interrupt(log->interrupt_context,transition,sector); }

static void hash_sector(const unsigned char *bytes,unsigned char *digest)
{
    struct sha256 hash;
    sha256_init(&hash);sha256_update(&hash,bytes,OURFS_V7_SECTOR);sha256_final(&hash,digest);
}
static enum fs_result inspect(const struct ourfs_v7_journal *log,struct record *record)
{
    unsigned char header[OURFS_V7_SECTOR],payload[OURFS_V7_SECTOR],digest[32];
    if (block_read(log->device,log->start,header)!=BLOCK_OK) { return FS_IO; }
    record->count=0;
    if (same(header,empty,sizeof(header))) { return FS_OK; }
    uint64_t found=get64(header+8);
    if (!same(header,magic,sizeof(magic)) || !found || found>=reservation(log)) { return FS_CORRUPT; }
    struct sha256 hash;
    sha256_init(&hash);sha256_update(&hash,header,SEAL);
    for (unsigned i=0;i<found;++i) {
        uint64_t lba=get64(header+TARGETS+8*i);
        if (!in_home(log,lba)) { return FS_CORRUPT; }
        for (unsigned j=0;j<i;++j) { if (record->sector[j].lba==lba) { return FS_CORRUPT; } }
        if (block_read(log->device,log->start+1+i,payload)!=BLOCK_OK) { return FS_IO; }
        record->sector[i].lba=lba;
        hash_sector(payload,record->sector[i].digest);
        sha256_update(&hash,payload,sizeof(payload));
    }
    sha256_final(&hash,digest);
    if (!same(digest,header+SEAL,sizeof(digest))) { return FS_CORRUPT; }
    record->count=(unsigned)found;
    return FS_OK;
}
static enum fs_result clear_after_flush(const struct ourfs_v7_journal *log)
{
    if (block_flush(log->device)!=BLOCK_OK || block_write(log->device,log->start,empty)!=BLOCK_OK ||
        block_flush(log->device)!=BLOCK_OK) { return FS_IO; }
    return FS_OK;
}

enum fs_result ourfs_v7_check(const struct ourfs_v7_journal *log,bool *committed)
{
    if (!layout_ok(log) || !committed) { return FS_BAD_ARGUMENT; }
    struct record record;
    enum fs_result result=inspect(log,&record);
    if (result==FS_OK) { *committed=record.count!=0; }
    return result;
}
enum fs_result ourfs_v7_replay(const struct ourfs_v7_journal *log)
{
    if (!layout_ok(log)) { return FS_BAD_ARGUMENT; }
    if (!log->device->write || !log->device->flush) { return FS_READ_ONLY; }
    struct record record;
    enum fs_result result=inspect(log,&record);
    if (result!=FS_OK || !record.count) { return result; }
    unsigned char payload[OURFS_V7_SECTOR],digest[32];
    for (unsigned i=0;i<record.count;++i) {
        if (block_read(log->device,log->start+1+i,payload)!=BLOCK_OK) { return FS_IO; }
        hash_sector(payload,digest);
        if (!same(digest,record.sector[i].digest,sizeof(digest))) { return FS_CORRUPT; }
        if (block_write(log->device,record.sector[i].lba,payload)!=BLOCK_OK) { return FS_IO; }
        if (interrupted(log,OURFS_V7_REPLAY_HOME_SECTOR,i)) { return FS_IO; }
    }
    return clear_after_flush(log);
}
enum fs_result ourfs_v7_commit(const struct ourfs_v7_journal *log,const struct ourfs_v7_edit *edits,unsigned count)
{
    if (!layout_ok(log) || !edits || !count || count>=reservation(log)) { return FS_BAD_ARGUMENT; }
    if (!log->device->write || !log->device->flush) { return FS_READ_ONLY; }
    for (unsigned i=0;i<count;++i) {
        if (!in_home(log,edits[i].lba)) { return FS_BAD_ARGUMENT; }
        for (unsigned j=0;j<i;++j) { if (edits[j].lba==edits[i].lba) { return FS_BAD_ARGUMENT; } }
    }
    unsigned char header[OURFS_V7_SECTOR];
    if (block_read(log->device,log->start,header)!=BLOCK_OK) { return FS_IO; }
    if (!same(header,empty,sizeof(header))) { return FS_BUSY; }
    memcpy(header,magic,sizeof(magic));put64(header+8,count);
    for (unsigned i=0;i<count;++i) { put64(header+TARGETS+8*i,edits[i].lba); }
    struct sha256 hash;
    sha256_init(&hash);sha256_update(&hash,header,SEAL);
    for (unsigned i=0;i<count;++i) {
        if (block_write(log->device,log->start+1+i,edits[i].bytes)!=BLOCK_OK) { return FS_IO; }
        sha256_update(&hash,edits[i].bytes,OURFS_V7_SECTOR);
    }
    sha256_final(&hash,header+SEAL);
    if (block_flush(log->device)!=BLOCK_OK || interrupted(log,OURFS_V7_BEFORE_PUBLICATION,0) ||
        block_write(log->device,log->start,header)!=BLOCK_OK || block_flush(log->device)!=BLOCK_OK ||
        interrupted(log,OURFS_V7_AFTER_PUBLICATION,0)) { return FS_IO; }
    for (unsigned i=0;i<count;++i) {
        if (block_write(log->device,edits[i].lba,edits[i].bytes)!=BLOCK_OK) { return FS_IO; }
    }
    return clear_after_flush(log);
}
