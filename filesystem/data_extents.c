#include "data_extents.h"
#include "heap.h"
#include "memory.h"
#include "persist.h"
#include "sha256.h"
#include <string.h>

enum {
    SECTOR_BYTES=512, EXTENT_BLOCK=4096, SECTORS_PER_BLOCK=8, SECTORS_PER_GIB=2097152,
    INDEX_LIMIT=2*1024*1024, RECORD_BYTES=48, RUN_BYTES=12, PATH_LIMIT=RAMFS_PATH_MAX-7
};
struct checkpoint {
    struct data_extent_slot status;
    uint64_t used;
    uint32_t bytes,nodes;
    unsigned char digest[32];
};
static uint16_t u16(const unsigned char *p) { return (uint16_t)(p[0]+((unsigned)p[1]<<8)); }
static uint32_t u32(const unsigned char *p) { return u16(p)|((uint32_t)u16(p+2)<<16); }
static uint64_t u64(const unsigned char *p) { return u32(p)|((uint64_t)u32(p+4)<<32); }
static bool zeros(const unsigned char *p,size_t bytes)
{
    while (bytes--) { if (*p++) { return false; } }
    return true;
}
static bool equal(const unsigned char *a,const void *b,size_t bytes)
{
    const unsigned char *other=b;
    while (bytes--) { if (*a++!=*other++) { return false; } }
    return true;
}
static bool digest_ok(const void *bytes,size_t size,const unsigned char expected[32])
{
    struct sha256 hash;
    unsigned char digest[32];
    sha256_init(&hash);sha256_update(&hash,bytes,size);sha256_final(&hash,digest);
    return equal(digest,expected,sizeof(digest));
}
static uint64_t slot_block(const struct data_extents *v,unsigned slot)
{ return 2+(uint64_t)slot*v->slot_blocks; }

/* Verification uses uncached reads. The partition bounds also cover every
 * batched request, including on transports that lack their own end check. */
static enum fs_result sectors(const struct data_extents *v,uint64_t first,unsigned count,unsigned char *out)
{
    if (first>=v->sectors || count>v->sectors-first) { return FS_CORRUPT; }
    while (count) {
        unsigned batch=count<BLOCK_BATCH_SECTORS ? count : BLOCK_BATCH_SECTORS;
        enum block_result r;
        if (batch>1 && v->disk.read_batch) {
            if (v->disk.check_media && v->disk.check_media(v->disk.context)!=BLOCK_OK) { return FS_IO; }
            r=v->disk.read_batch(v->disk.context,v->start+first,out,batch);
        } else {
            batch=1;r=block_read(&v->disk,v->start+first,out);
        }
        if (r!=BLOCK_OK) { return FS_IO; }
        first+=batch;
        out+=batch*SECTOR_BYTES;
        count-=batch;
    }
    return FS_OK;
}
static bool valid_super(const struct data_extents *v,const unsigned char *p)
{
    return equal(p,"OUROSE06",8) && u32(p+8)==EXTENT_BLOCK && u32(p+12)==DATA_EXTENT_SLOTS &&
           u64(p+16)==v->sectors/SECTORS_PER_BLOCK && u32(p+24)==v->slot_blocks &&
           u32(p+28)==v->bitmap_bytes && u64(p+32)==v->first_block &&
           zeros(p+40,24) && digest_ok(p,64,p+64) && zeros(p+96,EXTENT_BLOCK-96);
}
static enum fs_result superblocks(const struct data_extents *v,unsigned *valid)
{
    unsigned char p[EXTENT_BLOCK];
    *valid=0;
    for (unsigned i=0;i<2;++i) {
        enum fs_result r=sectors(v,i*SECTORS_PER_BLOCK,SECTORS_PER_BLOCK,p);
        if (r!=FS_OK) { return r; }
        if (valid_super(v,p)) { *valid|=1u<<i; }
    }
    /* Previous formats can also occupy a large type-DA partition. */
    if (!*valid) {
        enum fs_result r=sectors(v,0,1,p);
        if (r!=FS_OK) { return r; }
        return equal(p,"OUROSDAT",8) ? FS_UNSUPPORTED : FS_CORRUPT;
    }
    return FS_OK;
}
static enum fs_result read_checkpoint(const struct data_extents *v,unsigned slot,struct checkpoint *c)
{
    unsigned char p[EXTENT_BLOCK];
    enum fs_result r=sectors(v,slot_block(v,slot)*SECTORS_PER_BLOCK,SECTORS_PER_BLOCK,p);
    if (r!=FS_OK) { return r; }
    if (zeros(p,sizeof(p))) { return FS_OK; }
    c->status.state=DATA_EXTENT_INVALID;
    uint64_t generation=u64(p+8);
    uint32_t bytes=u32(p+16),nodes=u32(p+20);
    uint64_t used=u64(p+24);
    if (!equal(p,"OUROSX06",8) || !generation || generation>INT64_MAX ||
        (generation-1)%DATA_EXTENT_SLOTS!=slot || bytes<v->bitmap_bytes ||
        bytes-v->bitmap_bytes>INDEX_LIMIT || nodes>DATA_EXTENT_NODES ||
        used>v->sectors/SECTORS_PER_BLOCK-v->first_block ||
        !digest_ok(p,64,p+64) || !zeros(p+96,sizeof(p)-96)) { return FS_OK; }
    c->status.generation=generation;
    c->bytes=bytes;c->nodes=nodes;c->used=used;
    memcpy(c->digest,p+32,sizeof(c->digest));
    return FS_OK;
}

static bool directory(const unsigned char *p) { return u16(p+2)==2; }
static const unsigned char *entry_path(const unsigned char *p) { return p+RECORD_BYTES; }
static const unsigned char *entry_runs(const unsigned char *p) { return entry_path(p)+u16(p); }
static unsigned parent_length(const unsigned char *path,unsigned length)
{
    while (length && path[length-1]!='/') { --length; }
    return length ? length-1 : 0;
}
static bool valid_path(const unsigned char *name,unsigned length)
{
    for (unsigned at=0,end=0;at<length;at=end+1) {
        end=at;
        while (end<length && name[end]!='/') {
            if (name[end]<33 || name[end]>126 || name[end]=='\\') { return false; }
            ++end;
        }
        unsigned n=end-at;
        if (!n || n>RAMFS_NAME_MAX || (name[at]=='.' && (n==1 || (n==2 && name[at+1]=='.')))) { return false; }
    }
    return name[length-1]!='/';
}
static unsigned search(const unsigned char *index,const uint32_t *entries,unsigned nodes,
                       const unsigned char *key,unsigned length,bool *found)
{
    unsigned lower=0,upper=nodes;
    *found=false;
    while (lower<upper) {
        unsigned middle=lower+(upper-lower)/2;
        const unsigned char *p=index+entries[middle],*name=entry_path(p);
        unsigned size=u16(p),n=length<size ? length : size;
        unsigned i=0;
        while (i<n && key[i]==name[i]) { ++i; }
        int order=i==n ? (int)length-(int)size : (int)key[i]-(int)name[i];
        if (!order) { *found=true;return middle; }
        if (order<0) { upper=middle; } else { lower=middle+1; }
    }
    return lower;
}
static bool consume_blocks(unsigned char *map,uint64_t first,uint64_t count)
{
    while (count) {
        unsigned bit=(unsigned)(first%8),take=8-bit;
        if (take>count) { take=(unsigned)count; }
        unsigned mask=((1u<<take)-1)<<bit;
        unsigned char *byte=map+first/8;
        if ((*byte&mask)!=mask) { return false; }
        *byte=(unsigned char)(*byte&~mask);
        first+=take;count-=take;
    }
    return true;
}
static bool valid_index(const struct data_extents *v,const struct checkpoint *c,unsigned char *map,
                        const unsigned char *index,uint32_t *entries)
{
    uint64_t used=0,blocks=v->sectors/SECTORS_PER_BLOCK;
    uint32_t at=0,bytes=c->bytes-v->bitmap_bytes;
    for (unsigned i=0;i<c->nodes;++i) {
        if (bytes-at<RECORD_BYTES) { return false; }
        const unsigned char *p=index+at;
        unsigned length=u16(p),kind=u16(p+2);
        uint32_t runs=u32(p+4);
        uint64_t size=u64(p+8);
        if (!length || length>PATH_LIMIT || (kind!=1 && kind!=2) ||
            length>bytes-at-RECORD_BYTES || runs>(bytes-at-RECORD_BYTES-length)/RUN_BYTES ||
            size>(uint64_t)v->sectors*SECTOR_BYTES || !valid_path(entry_path(p),length) ||
            (kind==2 && (size || runs || !zeros(p+16,32)))) { return false; }
        const unsigned char *run=entry_runs(p);
        uint64_t need=(size+EXTENT_BLOCK-1)/EXTENT_BLOCK;
        for (uint32_t n=0;n<runs;++n,run+=RUN_BYTES) {
            uint64_t first=u64(run);
            unsigned count=u32(run+8);
            if (first<v->first_block || first>=blocks || !count || count>blocks-first ||
                count>need || !consume_blocks(map,first,count)) { return false; }
            need-=count;used+=count;
        }
        if (need) { return false; }
        bool found;
        unsigned pos=search(index,entries,i,entry_path(p),length,&found);
        if (found) { return false; }
        for (unsigned j=i;j>pos;--j) { entries[j]=entries[j-1]; }
        entries[pos]=at;
        at+=RECORD_BYTES+length+runs*RUN_BYTES;
    }
    if (at!=bytes || used!=c->used || !zeros(map,v->bitmap_bytes)) { return false; }
    for (unsigned i=0;i<c->nodes;++i) {
        const unsigned char *p=index+entries[i];
        unsigned length=parent_length(entry_path(p),u16(p));
        if (!length) { continue; }
        bool found;
        unsigned parent=search(index,entries,c->nodes,entry_path(p),length,&found);
        if (!found || !directory(index+entries[parent])) { return false; }
    }
    return true;
}
static enum fs_result validate_files(const struct data_extents *v,const unsigned char *index,
                                     const uint32_t *entries,unsigned nodes)
{
    unsigned char buffer[EXTENT_BLOCK];
    for (unsigned i=0;i<nodes;++i) {
        const unsigned char *p=index+entries[i];
        if (directory(p)) { continue; }
        struct sha256 hash;
        sha256_init(&hash);
        uint64_t remaining=u64(p+8);
        const unsigned char *run=entry_runs(p);
        for (uint32_t n=0;n<u32(p+4);++n,run+=RUN_BYTES) {
            uint64_t block=u64(run);
            for (unsigned b=0;b<u32(run+8);++b) {
                enum fs_result r=sectors(v,(block+b)*SECTORS_PER_BLOCK,SECTORS_PER_BLOCK,buffer);
                if (r!=FS_OK) { return r; }
                unsigned bytes=remaining<sizeof(buffer) ? (unsigned)remaining : sizeof(buffer);
                if (!zeros(buffer+bytes,sizeof(buffer)-bytes)) { return FS_CORRUPT; }
                sha256_update(&hash,buffer,bytes);
                remaining-=bytes;
            }
        }
        unsigned char digest[32];
        sha256_final(&hash,digest);
        if (!equal(digest,p+16,sizeof(digest))) { return FS_CORRUPT; }
    }
    return FS_OK;
}
static enum fs_result verify(const struct data_extents *v,unsigned slot,const struct checkpoint *c,
                             struct data_extents *mounted)
{
    unsigned pages=(c->bytes+EXTENT_BLOCK-1)/EXTENT_BLOCK;
    uint64_t address;
    if (!page_alloc_run(pages,&address)) { return FS_NO_MEMORY; }
    unsigned char *map=(void *)(uintptr_t)address,*index=map+v->bitmap_bytes;
    uint32_t *entries=c->nodes ? kcalloc(c->nodes,sizeof(*entries)) : NULL;
    enum fs_result r=FS_NO_MEMORY;
    if (entries || !c->nodes) {
        r=sectors(v,(slot_block(v,slot)+1)*SECTORS_PER_BLOCK,(c->bytes+SECTOR_BYTES-1)/SECTOR_BYTES,map);
        if (r==FS_OK) {
            r=digest_ok(map,c->bytes,c->digest) && valid_index(v,c,map,index,entries) ?
                validate_files(v,index,entries,c->nodes) : FS_CORRUPT;
        }
    }
    if (r==FS_OK && mounted) {
        unsigned bitmap_pages=v->bitmap_bytes/EXTENT_BLOCK;
        mounted->index=c->nodes ? index : NULL;
        mounted->entries=entries;mounted->nodes=c->nodes;
        mounted->slot=slot;mounted->generation=c->status.generation;
        memcpy(mounted->digest,c->digest,sizeof(mounted->digest));
        (void)page_free_run(address,bitmap_pages);
    } else {
        (void)kfree(entries);
        (void)page_free_run(address,pages);
    }
    return r;
}

enum fs_result data_extents_mount(struct data_extents *out,const struct block_device *device)
{
    if (!out || !device) { return FS_BAD_ARGUMENT; }
    if (out->generation) { return FS_BUSY; }
    if (!device->read || !device->capacity_known || device->sectors<2u*SECTORS_PER_GIB) { return FS_UNSUPPORTED; }
    unsigned char mbr[SECTOR_BYTES];
    struct data_extents v={.disk=*device};
    v.disk.cached=false;v.disk.write=NULL;v.disk.write_batch=NULL;v.disk.flush=NULL;
    if (block_read(&v.disk,0,mbr)!=BLOCK_OK) { return FS_IO; }
    enum fs_result r=persist_data_partition(mbr,device->sectors,&v.start,&v.sectors);
    if (r!=FS_OK) { return FS_UNSUPPORTED; }
    if (v.sectors<2u*SECTORS_PER_GIB || v.sectors>64u*SECTORS_PER_GIB || v.sectors%SECTORS_PER_GIB) { return FS_UNSUPPORTED; }
    v.bitmap_bytes=v.sectors/SECTORS_PER_BLOCK/8;
    v.slot_blocks=1+(v.bitmap_bytes+INDEX_LIMIT)/EXTENT_BLOCK;
    v.first_block=2+DATA_EXTENT_SLOTS*v.slot_blocks;
    r=superblocks(&v,&v.superblocks);
    if (r!=FS_OK) { return r; }
    struct checkpoint checkpoints[DATA_EXTENT_SLOTS]={0};
    for (unsigned i=0;i<DATA_EXTENT_SLOTS;++i) {
        r=read_checkpoint(&v,i,&checkpoints[i]);
        if (r!=FS_OK) { return r; }
    }
    for (unsigned attempt=0;attempt<DATA_EXTENT_SLOTS;++attempt) {
        unsigned best=0;
        for (unsigned i=1;i<DATA_EXTENT_SLOTS;++i) {
            if (checkpoints[i].status.generation>checkpoints[best].status.generation) { best=i; }
        }
        if (!checkpoints[best].status.generation) { break; }
        r=verify(&v,best,&checkpoints[best],&v);
        if (r==FS_OK) { *out=v;return FS_OK; }
        if (r!=FS_CORRUPT) { return r; }
        checkpoints[best].status.generation=0;
    }
    return FS_CORRUPT;
}
enum fs_result data_extents_check(const struct data_extents *v,struct data_extent_report *out)
{
    if (!v || !out) { return FS_BAD_ARGUMENT; }
    if (!v->generation) { return FS_NOT_READY; }
    struct data_extent_report report={.mounted_slot=v->slot,.mounted_generation=v->generation};
    enum fs_result r=superblocks(v,&report.superblocks);
    if (r!=FS_OK) { return r==FS_UNSUPPORTED ? FS_CORRUPT : r; }
    for (unsigned i=0;i<DATA_EXTENT_SLOTS;++i) {
        struct checkpoint c={0};
        r=read_checkpoint(v,i,&c);
        if (r!=FS_OK) { return r; }
        if (c.status.generation) {
            r=verify(v,i,&c,NULL);
            if (r!=FS_OK && r!=FS_CORRUPT) { return r; }
            if (r==FS_OK) {
                c.status.state=DATA_EXTENT_VALID;
                c.status.matches_mounted=i==v->slot && c.status.generation==v->generation &&
                    equal(v->digest,c.digest,sizeof(v->digest));
            }
        }
        report.slots[i]=c.status;
    }
    *out=report;
    return FS_OK;
}

static enum fs_result lookup(const struct data_extents *v,const char *path,const unsigned char **entry)
{
    if (!v || !path || path[0]!='/') { return FS_BAD_ARGUMENT; }
    if (!v->generation) { return FS_NOT_READY; }
    unsigned length=0;
    while (length<=PATH_LIMIT && path[1+length]) { ++length; }
    if (length>PATH_LIMIT) { return FS_PATH_TOO_LONG; }
    *entry=NULL;
    if (!length) { return FS_OK; }
    bool found;
    unsigned pos=search(v->index,v->entries,v->nodes,(const unsigned char *)path+1,length,&found);
    if (!found) { return FS_NOT_FOUND; }
    *entry=v->index+v->entries[pos];
    return FS_OK;
}
enum fs_result data_extents_stat(const struct data_extents *v,const char *path,bool *is_dir,uint64_t *size)
{
    if (!is_dir || !size) { return FS_BAD_ARGUMENT; }
    const unsigned char *entry;
    enum fs_result r=lookup(v,path,&entry);
    if (r==FS_OK) { *is_dir=!entry || directory(entry);*size=entry ? u64(entry+8) : 0; }
    return r;
}
static void emit_entry(const unsigned char *entry,unsigned parent,ramfs_emit emit,void *context)
{
    char name[RAMFS_NAME_MAX+1];
    const unsigned char *path=entry_path(entry);
    unsigned start=parent ? parent+1 : 0,length=u16(entry)-start;
    memcpy(name,path+start,length);name[length]=0;
    emit(name,directory(entry),(size_t)u64(entry+8),context);
}
enum fs_result data_extents_list(const struct data_extents *v,const char *path,ramfs_emit emit,void *context)
{
    if (!emit) { return FS_BAD_ARGUMENT; }
    const unsigned char *entry;
    enum fs_result r=lookup(v,path,&entry);
    if (r!=FS_OK) { return r; }
    if (entry && !directory(entry)) {
        emit_entry(entry,parent_length(entry_path(entry),u16(entry)),emit,context);
        return FS_OK;
    }
    unsigned length=entry ? u16(entry) : 0;
    for (unsigned i=0;i<v->nodes;++i) {
        const unsigned char *child=v->index+v->entries[i];
        const unsigned char *name=entry_path(child);
        if (parent_length(name,u16(child))==length && equal(name,path+1,length)) {
            emit_entry(child,length,emit,context);
        }
    }
    return FS_OK;
}
static enum fs_result read_bytes(const struct data_extents *v,uint64_t offset,unsigned char *out,size_t bytes)
{
    unsigned char sector[SECTOR_BYTES];
    while (bytes) {
        unsigned skip=(unsigned)(offset%SECTOR_BYTES);
        size_t take;
        enum fs_result r;
        if (!skip && bytes>=SECTOR_BYTES) {
            unsigned count=(unsigned)(bytes/SECTOR_BYTES>BLOCK_BATCH_SECTORS ? BLOCK_BATCH_SECTORS : bytes/SECTOR_BYTES);
            r=sectors(v,offset/SECTOR_BYTES,count,out);take=count*SECTOR_BYTES;
        } else {
            take=SECTOR_BYTES-skip;if (take>bytes) { take=bytes; }
            r=sectors(v,offset/SECTOR_BYTES,1,sector);
            if (r==FS_OK) { memcpy(out,sector+skip,take); }
        }
        if (r!=FS_OK) { return r; }
        offset+=take;out+=take;bytes-=take;
    }
    return FS_OK;
}
enum fs_result data_extents_read(const struct data_extents *v,const char *path,uint64_t offset,
                                 void *buffer,size_t capacity,size_t *count)
{
    if (!buffer || !count) { return FS_BAD_ARGUMENT; }
    *count=0;
    const unsigned char *entry;
    enum fs_result r=lookup(v,path,&entry);
    if (r!=FS_OK) { return r; }
    if (!entry || directory(entry)) { return FS_IS_DIR; }
    uint64_t size=u64(entry+8);
    if (offset>=size || !capacity) { return FS_OK; }
    size_t bytes=capacity;
    if (size-offset<bytes) { bytes=(size_t)(size-offset); }
    const unsigned char *run=entry_runs(entry);
    size_t done=0;
    for (uint32_t i=0;i<u32(entry+4) && done<bytes;++i,run+=RUN_BYTES) {
        uint64_t length=(uint64_t)u32(run+8)*EXTENT_BLOCK;
        if (offset>=length) { offset-=length;continue; }
        size_t take=bytes-done;
        if (length-offset<take) { take=(size_t)(length-offset); }
        r=read_bytes(v,u64(run)*EXTENT_BLOCK+offset,(unsigned char *)buffer+done,take);
        if (r!=FS_OK) { return r; }
        done+=take;offset=0;
    }
    if (done!=bytes) { return FS_CORRUPT; }
    *count=done;
    return FS_OK;
}
