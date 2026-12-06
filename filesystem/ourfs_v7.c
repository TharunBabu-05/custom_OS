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
    if (block_flush(log->device)!=BLOCK_OK || block_write(log->device,log->start,header)!=BLOCK_OK ||
        block_flush(log->device)!=BLOCK_OK) { return FS_IO; }
    for (unsigned i=0;i<count;++i) {
        if (block_write(log->device,edits[i].lba,edits[i].bytes)!=BLOCK_OK) { return FS_IO; }
    }
    return clear_after_flush(log);
}
enum { V7_REGULAR=1,V7_DIRECTORY=2,V7_EXTENTS=20 };
static bool valid_range(uint64_t start,uint64_t count,uint64_t first,uint64_t end)
{ return count && start>=first && start<end && count<=end-start; }

static enum fs_result read_block(const struct ourfs_v7_volume *v,uint64_t block,unsigned char *sector)
{
    return block_read(v->device,v->first+block*OURFS_V7_BLOCK_SECTORS,sector)==BLOCK_OK ? FS_OK : FS_IO;
}
enum fs_result ourfs_v7_volume_open(struct ourfs_v7_volume *out,const struct block_device *device,uint64_t first)
{
    if (!out || !device || !device->capacity_known || first>=device->sectors) { return FS_BAD_ARGUMENT; }
    unsigned char super[OURFS_V7_SECTOR];
    if (block_read(device,first,super)!=BLOCK_OK) { return FS_IO; }
    if (!same(super,(const unsigned char *)"OUROSFV7",8)) { return FS_UNSUPPORTED; }
    struct ourfs_v7_volume v={.device=device,.first=first,.blocks=get64(super+8),
        .inodes=get64(super+16),.bitmap=get64(super+24),.data=get64(super+32)};
    uint64_t inodes=get64(super+40);
    const uint64_t bits_per_bitmap_block=OURFS_V7_BLOCK_SECTORS*OURFS_V7_SECTOR*8;
    if (v.blocks<4 || v.blocks>(device->sectors-first)/OURFS_V7_BLOCK_SECTORS ||
        !inodes || inodes>OURFS_V7_INODES || v.data>=v.blocks) { return FS_CORRUPT; }
    uint64_t bitmap_blocks=(v.blocks-1)/bits_per_bitmap_block+1;
    if (bitmap_blocks>UINT32_MAX || !valid_range(v.inodes,inodes,1,v.data) ||
        !valid_range(v.bitmap,bitmap_blocks,1,v.data) ||
        (v.inodes<v.bitmap+bitmap_blocks && v.bitmap<v.inodes+inodes)) { return FS_CORRUPT; }
    uint64_t journal=get64(super+48),used=get64(super+56);
    if (journal || used) {
        uint64_t end=(v.inodes<v.bitmap ? v.inodes : v.bitmap)*OURFS_V7_BLOCK_SECTORS;
        if (used<2 || used>OURFS_V7_TX_MAX+1 ||
            !valid_range(journal,used,OURFS_V7_BLOCK_SECTORS,end)) { return FS_CORRUPT; }
        v.journal=(struct ourfs_v7_journal){.device=device,.start=first+journal,
            .home_first=first+end,.home_count=v.blocks*OURFS_V7_BLOCK_SECTORS-end,.log_sectors=(unsigned)used};
    }
    v.inode_count=(unsigned)inodes;v.bitmap_blocks=(unsigned)bitmap_blocks;
    *out=v;return FS_OK;
}
size_t ourfs_v7_workspace(const struct ourfs_v7_volume *v)
{
    uint64_t bytes=(v->blocks-1)/8+1;
    if (!v->blocks || bytes>SIZE_MAX || v->inode_count>OURFS_V7_INODES ||
        bytes>SIZE_MAX-v->inode_count*2u) { return 0; }
    return (size_t)bytes+v->inode_count*2u;
}
static bool set_bit(unsigned char *bits,uint64_t position)
{
    unsigned char *cell=&bits[position/8],mask=(unsigned char)(1u<<(position%8));
    if (*cell&mask) { return false; }
    *cell|=mask;
    return true;
}
static enum fs_result file_extents(const struct ourfs_v7_volume *v,unsigned char *bitmap,
    uint64_t extent,uint64_t file_blocks)
{
    uint64_t prior_end=0;
    while (extent) {
        if (extent<v->data || extent>=v->blocks || !set_bit(bitmap,extent)) { return FS_CORRUPT; }
        unsigned char sector[OURFS_V7_SECTOR];
        if (read_block(v,extent,sector)!=FS_OK) { return FS_IO; }
        uint64_t count=get64(sector+8);
        if (!count || count>V7_EXTENTS) { return FS_CORRUPT; }
        for (unsigned i=0;i<count;++i) {
            const unsigned char *row=sector+16+24*i;
            uint64_t logical=get64(row),physical=get64(row+8),blocks=get64(row+16);
            if (!valid_range(logical,blocks,prior_end,file_blocks) ||
                !valid_range(physical,blocks,v->data,v->blocks)) { return FS_CORRUPT; }
            for (uint64_t n=0;n<blocks;++n) {
                if (!set_bit(bitmap,physical+n)) { return FS_CORRUPT; }
            }
            prior_end=logical+blocks;
        }
        extent=get64(sector);
    }
    return FS_OK;
}
static bool entry_name(const unsigned char *name)
{
    unsigned n=0;
    while (n<64 && name[n]) {
        if (name[n]<' ' || name[n]>'~' || name[n]=='/') { return false; }
        ++n;
    }
    return n && n<64 && !(name[0]=='.' && (n==1 || (n==2 && name[1]=='.')));
}
static unsigned parent_at(const unsigned char *parents,unsigned inode)
{ return (unsigned)parents[2*(inode-1)]|((unsigned)parents[2*(inode-1)+1]<<8); }

enum fs_result ourfs_v7_validate(const struct ourfs_v7_volume *v,void *workspace,size_t capacity)
{
    if (!v || !v->device || !workspace) { return FS_BAD_ARGUMENT; }
    size_t required=ourfs_v7_workspace(v);
    if (!required || capacity<required) { return FS_NO_SPACE; }
    unsigned char *bits=workspace;
    size_t bytes=(size_t)((v->blocks-1)/8+1);
    unsigned char *parents=bits+bytes;
    memset(bits,0,required);
    for (uint64_t i=0;i<v->data;++i) { (void)set_bit(bits,i); }
    for (unsigned n=1;n<=v->inode_count;++n) {
        unsigned char inode[OURFS_V7_SECTOR];
        if (read_block(v,v->inodes+n-1,inode)!=FS_OK) { return FS_IO; }
        uint64_t kind=get64(inode),parent=get64(inode+8),length=get64(inode+16),extent=get64(inode+24);
        if (!kind && n!=1) {
            if (!same(inode,empty,sizeof(inode))) { return FS_CORRUPT; }
            continue;
        }
        if ((kind!=V7_REGULAR && kind!=V7_DIRECTORY) ||
            (n==1 ? kind!=V7_DIRECTORY || parent!=1 || inode[32] :
                    !parent || parent>v->inode_count || parent==n || !entry_name(inode+32)) ||
            (kind==V7_DIRECTORY && (length || extent))) { return FS_CORRUPT; }
        if (n>1) {
            unsigned char previous[OURFS_V7_SECTOR];
            for (unsigned i=2;i<n;++i) {
                if ((parent_at(parents,i)&0x7fffu)!=parent) { continue; }
                if (read_block(v,v->inodes+i-1,previous)!=FS_OK) { return FS_IO; }
                for (unsigned k=0;k<64;++k) {
                    if (inode[32+k]!=previous[32+k]) { break; }
                    if (!inode[32+k]) { return FS_CORRUPT; }
                }
            }
        }
        parents[2*(n-1)]=(unsigned char)parent;
        parents[2*(n-1)+1]=(unsigned char)(parent>>8)|(kind==V7_DIRECTORY ? 0x80 : 0);
        uint64_t file_blocks=length ? (length-1)/(OURFS_V7_BLOCK_SECTORS*OURFS_V7_SECTOR)+1 : 0;
        enum fs_result r=file_extents(v,bits,extent,file_blocks);
        if (r!=FS_OK) { return r; }
    }
    for (unsigned n=2;n<=v->inode_count;++n) {
        unsigned parent=parent_at(parents,n);
        for (unsigned depth=0;parent && (parent&0x7fffu)!=1;++depth) {
            parent=parent_at(parents,parent&0x7fffu);
            if (!(parent&0x8000u) || depth>=v->inode_count) { return FS_CORRUPT; }
        }
    }
    for (uint64_t i=0;i<(uint64_t)v->bitmap_blocks*OURFS_V7_BLOCK_SECTORS;++i) {
        unsigned char sector[OURFS_V7_SECTOR];
        if (block_read(v->device,v->first+v->bitmap*OURFS_V7_BLOCK_SECTORS+i,sector)!=BLOCK_OK) { return FS_IO; }
        uint64_t offset=i*OURFS_V7_SECTOR;
        size_t remaining=offset<bytes ? bytes-(size_t)offset : 0;
        if (remaining>sizeof(sector)) { remaining=sizeof(sector); }
        if ((remaining && !same(sector,bits+offset,remaining)) ||
            !same(sector+remaining,empty,sizeof(sector)-remaining)) { return FS_CORRUPT; }
    }
    return FS_OK;
}

static enum fs_result inode_at(const struct ourfs_v7_volume *v,unsigned number,unsigned char *sector)
{ return read_block(v,v->inodes+number-1,sector); }

static enum fs_result lookup(const struct ourfs_v7_volume *v,const char *path,unsigned *id,unsigned char *inode)
{
    if (!v || !v->inode_count || !path || *path!='/') { return FS_BAD_ARGUMENT; }
    unsigned parent=1;
    enum fs_result r=inode_at(v,1,inode);
    if (r!=FS_OK) { return r; }
    while (*path) {
        while (*path=='/') { ++path; }
        if (!*path) { break; }
        if (get64(inode)!=V7_DIRECTORY) { return FS_NOT_DIR; }
        const char *begin=path;
        unsigned bytes=0;
        while (*path && *path!='/') { ++path;++bytes; }
        if (bytes>=64) { return FS_NAME_TOO_LONG; }
        unsigned child=2;
        for (;child<=v->inode_count;++child) {
            r=inode_at(v,child,inode);
            if (r!=FS_OK) { return r; }
            if (get64(inode) && get64(inode+8)==parent && !inode[32+bytes] &&
                same(inode+32,(const unsigned char *)begin,bytes)) { break; }
        }
        if (child>v->inode_count) { return FS_NOT_FOUND; }
        parent=child;
    }
    *id=parent;return FS_OK;
}
enum fs_result ourfs_v7_stat(const struct ourfs_v7_volume *v,const char *path,bool *directory,uint64_t *bytes)
{
    if (!directory || !bytes) { return FS_BAD_ARGUMENT; }
    unsigned id;
    unsigned char inode[OURFS_V7_SECTOR];
    enum fs_result r=lookup(v,path,&id,inode);
    if (r==FS_OK) { *directory=get64(inode)==V7_DIRECTORY;*bytes=get64(inode+16); }
    return r;
}
enum fs_result ourfs_v7_list(const struct ourfs_v7_volume *v,const char *path,ramfs_emit emit,void *context)
{
    if (!emit) { return FS_BAD_ARGUMENT; }
    unsigned id;
    unsigned char inode[OURFS_V7_SECTOR];
    enum fs_result r=lookup(v,path,&id,inode);
    if (r!=FS_OK) { return r; }
    if (get64(inode)!=V7_DIRECTORY) {
        emit((const char *)inode+32,false,(size_t)get64(inode+16),context);
        return FS_OK;
    }
    for (unsigned number=2;number<=v->inode_count;++number) {
        r=inode_at(v,number,inode);
        if (r!=FS_OK) { return r; }
        uint64_t kind=get64(inode);
        if (kind && get64(inode+8)==id) {
            if (!entry_name(inode+32)) { return FS_CORRUPT; }
            emit((const char *)inode+32,kind==V7_DIRECTORY,(size_t)get64(inode+16),context);
        }
    }
    return FS_OK;
}
enum fs_result ourfs_v7_read(const struct ourfs_v7_volume *v,const char *path,uint64_t offset,void *buffer,
                            size_t capacity,size_t *count)
{
    if (!count || (capacity && !buffer)) { return FS_BAD_ARGUMENT; }
    *count=0;
    unsigned id;
    unsigned char inode[OURFS_V7_SECTOR];
    enum fs_result r=lookup(v,path,&id,inode);
    if (r!=FS_OK) { return r; }
    if (get64(inode)==V7_DIRECTORY) { return FS_IS_DIR; }
    uint64_t length=get64(inode+16),extent=get64(inode+24);
    if (offset>=length || !capacity) { return FS_OK; }
    size_t bytes=length-offset<capacity ? (size_t)(length-offset) : capacity;
    unsigned char *output=buffer;
    memset(output,0,bytes);
    const uint64_t block_bytes=OURFS_V7_BLOCK_SECTORS*OURFS_V7_SECTOR;
    uint64_t file_blocks=(length-1)/block_bytes+1,prior=0,walked=0;
    while (extent) {
        unsigned char leaf[OURFS_V7_SECTOR];
        if (extent<v->data || extent>=v->blocks || ++walked>v->blocks) { return FS_CORRUPT; }
        if (read_block(v,extent,leaf)!=FS_OK) { return FS_IO; }
        uint64_t entries=get64(leaf+8);
        if (!entries || entries>V7_EXTENTS) { return FS_CORRUPT; }
        for (unsigned i=0;i<entries;++i) {
            const unsigned char *row=leaf+16+24*i;
            uint64_t logical=get64(row),physical=get64(row+8),span=get64(row+16);
            if (!valid_range(logical,span,prior,file_blocks) ||
                !valid_range(physical,span,v->data,v->blocks)) { return FS_CORRUPT; }
            prior=logical+span;
            if (logical>(offset+bytes-1)/block_bytes) { *count=bytes;return FS_OK; }
            if (prior<=offset/block_bytes) { continue; }
            uint64_t first=logical*block_bytes;
            uint64_t at=offset>first ? offset : first;
            uint64_t end=prior==file_blocks ? length : prior*block_bytes;
            if (end>offset+bytes) { end=offset+bytes; }
            while (at<end) {
                unsigned char sector[OURFS_V7_SECTOR];
                uint64_t relative=at-first;
                unsigned within=(unsigned)(relative%OURFS_V7_SECTOR);
                size_t n=OURFS_V7_SECTOR-within;
                if (n>end-at) { n=(size_t)(end-at); }
                if (block_read(v->device,v->first+physical*OURFS_V7_BLOCK_SECTORS+
                    relative/OURFS_V7_SECTOR,sector)!=BLOCK_OK) { return FS_IO; }
                memcpy(output+(size_t)(at-offset),sector+within,n);at+=n;
            }
        }
        extent=get64(leaf);
    }
    *count=bytes;return FS_OK;
}
