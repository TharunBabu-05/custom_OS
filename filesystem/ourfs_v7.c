/* OurFS v7 physical redo journal and checked extent/inode volume engine. All fields use little-endian sectors. */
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

enum { V7_REGULAR=1,V7_DIRECTORY=2,V7_STAGED_REGULAR=3,V7_STAGED_DIRECTORY=4,
       V7_EXTENTS=20,V7_CHECKED_ROW=56,V7_INDEX_ROW=48,V7_INDEX_HDR=32,
       V7_BLOCK_BYTES=OURFS_V7_BLOCK_SECTORS*OURFS_V7_SECTOR };
enum { INODE_MODE=96,INODE_UID=104,INODE_GID=112,MODE_PRESENT=01000,
       INODE_STAGE_ORIGIN=120,INODE_STAGE_DONE=128,INODE_STAGE_CURSOR=136 };
enum { ROOT_STAGE_ROOT=128,ROOT_STAGE_PARENT=136,ROOT_STAGE_SOURCE=144,ROOT_STAGE_CURSOR=152,
       ROOT_EXT_COUNT=160,ROOT_EXT_INDIRECT=168,ROOT_EXT_DIRECT=176,
       ROOT_DIRECT_EXT=(OURFS_V7_SECTOR-ROOT_EXT_DIRECT)/8,
       IND_ENTRIES_PER_SEC=OURFS_V7_SECTOR/8,
       IND_ENTRIES_MAX=OURFS_V7_BLOCK_SECTORS*IND_ENTRIES_PER_SEC };
enum { PARENT_ID_MASK=0x3fffu,PARENT_STAGE_BIT=0x4000u,PARENT_DIR_BIT=0x8000u };
/* Bit 63 set prevents an index magic signature from ever matching a valid leaf next-block number. */
static const unsigned char idx_magic[8]={'O','U','R','I','D','X','7',0x80};
_Static_assert(V7_INDEX_HDR+OURFS_V7_INDEX_ROWS*V7_INDEX_ROW<=OURFS_V7_SECTOR,"index node fits one sector");
_Static_assert(ROOT_EXT_DIRECT+ROOT_DIRECT_EXT*8==OURFS_V7_SECTOR,"root extension slots fill sector");
_Static_assert((unsigned)OURFS_V7_INODES<=(unsigned)PARENT_ID_MASK,"inode IDs fit parent reachability table");

static bool valid_range(uint64_t start,uint64_t count,uint64_t first,uint64_t end)
{ return count && start>=first && start<end && count<=end-start; }

static uint64_t block_lba(const struct ourfs_v7_volume *v,uint64_t block)
{ return v->first+block*OURFS_V7_BLOCK_SECTORS; }

static enum fs_result read_block(const struct ourfs_v7_volume *v,uint64_t block,unsigned char *sector)
{
    return block_read(v->device,block_lba(v,block),sector)==BLOCK_OK ? FS_OK : FS_IO;
}

static unsigned char *staged(struct ourfs_v7_mutation *work,uint64_t lba)
{
    for (unsigned i=0;i<work->count;++i) {
        if (work->edits[i].lba==lba) { return work->edits[i].bytes; }
    }
    return NULL;
}

static enum fs_result stage(struct ourfs_v7_mutation *work,uint64_t lba,const unsigned char *bytes)
{
    unsigned char *target=staged(work,lba);
    if (!target) {
        if (work->count==OURFS_V7_MUTATION_EDITS) { return FS_NO_SPACE; }
        struct ourfs_v7_edit *edit=&work->edits[work->count++];
        edit->lba=lba;target=edit->bytes;
    }
    memcpy(target,bytes,OURFS_V7_SECTOR);
    return FS_OK;
}

static enum fs_result read_sector_staged(const struct ourfs_v7_volume *v,struct ourfs_v7_mutation *work,
                                       uint64_t lba,unsigned char *sector)
{
    unsigned char *latest=work ? staged(work,lba) : NULL;
    if (latest) { memcpy(sector,latest,OURFS_V7_SECTOR);return FS_OK; }
    return block_read(v->device,lba,sector)==BLOCK_OK ? FS_OK : FS_IO;
}

static unsigned max_ext_blocks(const struct ourfs_v7_volume *v)
{
    if (!v || !v->inode_count || v->inode_count>OURFS_V7_INODES) { return 0; }
    unsigned avail=(OURFS_V7_INODES-v->inode_count)/OURFS_V7_INODE_EXT_SLOTS;
    unsigned limit=ROOT_DIRECT_EXT+IND_ENTRIES_MAX;
    return avail<limit ? avail : limit;
}

static unsigned total_inodes_mut(const struct ourfs_v7_volume *v,struct ourfs_v7_mutation *work)
{
    if (!v || !v->device || !v->inode_count || v->inode_count>OURFS_V7_INODES) { return 0; }
    unsigned char root[OURFS_V7_SECTOR];
    if (read_sector_staged(v,work,block_lba(v,v->inodes),root)!=FS_OK) { return v->inode_count; }
    uint64_t ext=get64(root+ROOT_EXT_COUNT);
    if (ext>max_ext_blocks(v)) { return v->inode_count; }
    return v->inode_count+(unsigned)ext*OURFS_V7_INODE_EXT_SLOTS;
}

unsigned ourfs_v7_total_inodes(const struct ourfs_v7_volume *v)
{ return total_inodes_mut(v,NULL); }

static enum fs_result ext_slot_block_mut(const struct ourfs_v7_volume *v,struct ourfs_v7_mutation *work,
                                         const unsigned char *root,uint64_t slot,uint64_t *blk_out)
{
    uint64_t blk=0;
    if (slot<ROOT_DIRECT_EXT) {
        blk=get64(root+ROOT_EXT_DIRECT+slot*8);
    } else {
        uint64_t ind=get64(root+ROOT_EXT_INDIRECT);
        if (ind<v->data || ind>=v->blocks) { return FS_CORRUPT; }
        uint64_t idx=slot-ROOT_DIRECT_EXT;
        uint64_t sec=idx/IND_ENTRIES_PER_SEC,off=(idx%IND_ENTRIES_PER_SEC)*8;
        unsigned char buf[OURFS_V7_SECTOR];
        enum fs_result r=read_sector_staged(v,work,block_lba(v,ind)+sec,buf);
        if (r!=FS_OK) { return r; }
        blk=get64(buf+off);
    }
    if (blk<v->data || blk>=v->blocks) { return FS_CORRUPT; }
    *blk_out=blk;
    return FS_OK;
}

static enum fs_result inode_lba_mut(const struct ourfs_v7_volume *v,struct ourfs_v7_mutation *work,
                                    unsigned number,uint64_t *lba_out)
{
    if (!number) { return FS_CORRUPT; }
    if (number<=v->inode_count) {
        *lba_out=block_lba(v,v->inodes+number-1);
        return FS_OK;
    }
    unsigned char root[OURFS_V7_SECTOR];
    enum fs_result r=read_sector_staged(v,work,block_lba(v,v->inodes),root);
    if (r!=FS_OK) { return r; }
    uint64_t ext=get64(root+ROOT_EXT_COUNT);
    if (ext>max_ext_blocks(v)) { return FS_CORRUPT; }
    uint64_t rel=number-1-v->inode_count;
    uint64_t slot=rel/OURFS_V7_INODE_EXT_SLOTS,sec=rel%OURFS_V7_INODE_EXT_SLOTS;
    if (slot>=ext) { return FS_CORRUPT; }
    uint64_t blk=0;
    r=ext_slot_block_mut(v,work,root,slot,&blk);
    if (r!=FS_OK) { return r; }
    *lba_out=block_lba(v,blk)+sec;
    return FS_OK;
}

static enum fs_result inode_at_mut(const struct ourfs_v7_volume *v,struct ourfs_v7_mutation *work,
                                   unsigned number,unsigned char *sector)
{
    uint64_t lba=0;
    enum fs_result r=inode_lba_mut(v,work,number,&lba);
    return r==FS_OK ? read_sector_staged(v,work,lba,sector) : r;
}

static enum fs_result inode_at(const struct ourfs_v7_volume *v,unsigned number,unsigned char *sector)
{ return inode_at_mut(v,NULL,number,sector); }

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
    uint64_t features=get64(super+64);
    if ((features!=0 && features!=OURFS_V7_CHECKED && features!=(OURFS_V7_CHECKED|OURFS_V7_OWNERS)) ||
        (features && used<=OURFS_V7_MUTATION_EDITS)) { return FS_UNSUPPORTED; }
    v.features=(unsigned)features;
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
    if (!v || !v->blocks || !v->inode_count || v->inode_count>OURFS_V7_INODES) { return 0; }
    uint64_t bytes=(v->blocks-1)/8+1;
    unsigned bitmaps=v->features&OURFS_V7_CHECKED ? 2 : 1;
    unsigned total=ourfs_v7_total_inodes(v);
    if (!total || total>OURFS_V7_INODES || bytes>(SIZE_MAX-total*2u)/bitmaps) { return 0; }
    return (size_t)bytes*bitmaps+total*2u;
}

static bool has_bit(const unsigned char *bits,uint64_t position)
{ return (bits[position/8]&(1u<<(position%8)))!=0; }

static bool set_bit(unsigned char *bits,uint64_t position)
{
    unsigned char *cell=&bits[position/8],mask=(unsigned char)(1u<<(position%8));
    if (*cell&mask) { return false; }
    *cell|=mask;
    return true;
}

static enum fs_result checked_block(const struct ourfs_v7_volume *v,uint64_t first,
                                    const unsigned char *digest,unsigned char *output)
{
    struct sha256 hash;
    sha256_init(&hash);
    unsigned char scratch[OURFS_V7_SECTOR],result[32];
    for (unsigned i=0;i<OURFS_V7_BLOCK_SECTORS;++i) {
        unsigned char *sector=output ? output+i*OURFS_V7_SECTOR : scratch;
        if (block_read(v->device,v->first+first*OURFS_V7_BLOCK_SECTORS+i,sector)!=BLOCK_OK) { return FS_IO; }
        sha256_update(&hash,sector,OURFS_V7_SECTOR);
    }
    sha256_final(&hash,result);
    return same(result,digest,sizeof(result)) ? FS_OK : FS_CORRUPT;
}

/* Verify all 4 KiB sectors with a single-sector stack buffer while copying only the requested read window. */
static enum fs_result checked_block_slice(const struct ourfs_v7_volume *v,uint64_t physical,
                                          const unsigned char *digest,bool checked,
                                          uint64_t block_first_byte,uint64_t at,uint64_t end,
                                          unsigned char *output,uint64_t read_offset)
{
    struct sha256 hash;
    if (checked) { sha256_init(&hash); }
    unsigned char sector[OURFS_V7_SECTOR];
    for (unsigned s=0;s<OURFS_V7_BLOCK_SECTORS;++s) {
        uint64_t sec_first=block_first_byte+(uint64_t)s*OURFS_V7_SECTOR;
        uint64_t sec_end=sec_first+OURFS_V7_SECTOR;
        bool overlaps=sec_end>at && sec_first<end;
        if (!checked && !overlaps) { continue; }
        if (block_read(v->device,block_lba(v,physical)+s,sector)!=BLOCK_OK) { return FS_IO; }
        if (checked) { sha256_update(&hash,sector,OURFS_V7_SECTOR); }
        if (overlaps) {
            uint64_t a=at>sec_first ? at : sec_first;
            uint64_t b=end<sec_end ? end : sec_end;
            memcpy(output+(size_t)(a-read_offset),sector+(size_t)(a-sec_first),(size_t)(b-a));
        }
    }
    if (checked) {
        unsigned char result[32];
        sha256_final(&hash,result);
        if (!same(result,digest,sizeof(result))) { return FS_CORRUPT; }
    }
    return FS_OK;
}

static enum fs_result validate_leaf_sector(const struct ourfs_v7_volume *v,unsigned char *bitmap,bool shared,
                                           const unsigned char *sector,uint64_t min_logical,uint64_t max_end,
                                           bool in_tree,uint64_t *end_out)
{
    if (same(sector,idx_magic,sizeof(idx_magic))) { return FS_CORRUPT; }
    if (in_tree && get64(sector)!=0) { return FS_CORRUPT; }
    uint64_t count=get64(sector+8);
    bool checked=(v->features&OURFS_V7_CHECKED)!=0;
    unsigned step=checked ? V7_CHECKED_ROW : 24;
    if (!count || count>(checked ? OURFS_V7_LEAF_ROWS : V7_EXTENTS)) { return FS_CORRUPT; }
    uint64_t prior_end=min_logical;
    for (unsigned i=0;i<count;++i) {
        const unsigned char *row=sector+16+step*i;
        uint64_t logical=get64(row),physical=get64(row+8),blocks=get64(row+16);
        if (in_tree && !i && logical!=min_logical) { return FS_CORRUPT; }
        if (!valid_range(logical,blocks,prior_end,max_end) ||
            !valid_range(physical,blocks,v->data,v->blocks) || (checked && blocks!=1)) { return FS_CORRUPT; }
        for (uint64_t n=0;n<blocks;++n) {
            if (!shared && !set_bit(bitmap,physical+n)) { return FS_CORRUPT; }
        }
        if (checked) {
            enum fs_result r=checked_block(v,physical,row+24,NULL);
            if (r!=FS_OK) { return r; }
        }
        prior_end=logical+blocks;
    }
    if (end_out) { *end_out=prior_end; }
    return FS_OK;
}

static enum fs_result parse_index_header(const struct ourfs_v7_volume *v,const unsigned char *sector,
                                         uint64_t expected_first,uint64_t max_end,
                                         bool check_first,uint64_t expected_level,bool check_level,
                                         unsigned *level_out,unsigned *count_out)
{
    if (!same(sector,idx_magic,sizeof(idx_magic))) { return FS_CORRUPT; }
    uint64_t level=get64(sector+8),count=get64(sector+16);
    if (!level || level>OURFS_V7_TREE_MAX_LEVEL || (check_level && level!=expected_level) ||
        !count || count>OURFS_V7_INDEX_ROWS || !same(sector+24,empty,8) ||
        !same(sector+V7_INDEX_HDR+count*V7_INDEX_ROW,empty,
              OURFS_V7_SECTOR-V7_INDEX_HDR-count*V7_INDEX_ROW)) { return FS_CORRUPT; }
    bool checked=(v->features&OURFS_V7_CHECKED)!=0;
    uint64_t prev=expected_first;
    for (unsigned i=0;i<count;++i) {
        const unsigned char *row=sector+V7_INDEX_HDR+i*V7_INDEX_ROW;
        uint64_t first=get64(row),child=get64(row+8);
        if (child<v->data || child>=v->blocks) { return FS_CORRUPT; }
        if (!i) {
            if (check_first ? (first!=expected_first) : (first>=max_end)) { return FS_CORRUPT; }
        } else if (first<=prev || first>=max_end) { return FS_CORRUPT; }
        if (!checked && !same(row+16,empty,32)) { return FS_CORRUPT; }
        prev=first;
    }
    *level_out=(unsigned)level;*count_out=(unsigned)count;
    return FS_OK;
}

static enum fs_result validate_index_node(const struct ourfs_v7_volume *v,unsigned char *bitmap,bool shared,
                                          const unsigned char *sector,uint64_t expected_first,uint64_t max_end,
                                          bool check_first,uint64_t expected_level,bool check_level)
{
    unsigned level=0,count=0;
    enum fs_result r=parse_index_header(v,sector,expected_first,max_end,check_first,
                                        expected_level,check_level,&level,&count);
    if (r!=FS_OK) { return r; }
    bool checked=(v->features&OURFS_V7_CHECKED)!=0;
    for (unsigned i=0;i<count;++i) {
        const unsigned char *row=sector+V7_INDEX_HDR+i*V7_INDEX_ROW;
        uint64_t c_first=get64(row),c_blk=get64(row+8);
        uint64_t c_end=i+1<count ? get64(row+V7_INDEX_ROW) : max_end;
        if (!shared && !set_bit(bitmap,c_blk)) { return FS_CORRUPT; }
        unsigned char child[OURFS_V7_SECTOR];
        if (read_block(v,c_blk,child)!=FS_OK) { return FS_IO; }
        if (checked) {
            unsigned char dig[32];
            hash_sector(child,dig);
            if (!same(dig,row+16,sizeof(dig))) { return FS_CORRUPT; }
        }
        r=level==1 ? validate_leaf_sector(v,bitmap,shared,child,c_first,c_end,true,NULL) :
                     validate_index_node(v,bitmap,shared,child,c_first,c_end,true,level-1,true);
        if (r!=FS_OK) { return r; }
    }
    return FS_OK;
}

static enum fs_result file_extents(const struct ourfs_v7_volume *v,unsigned char *bitmap,
                                   unsigned char *leaves,uint64_t extent,uint64_t file_blocks)
{
    if (!extent) { return FS_OK; }
    if (extent<v->data || extent>=v->blocks) { return FS_CORRUPT; }
    bool shared=leaves && has_bit(leaves,extent);
    if (!shared && !set_bit(bitmap,extent)) { return FS_CORRUPT; }
    unsigned char sector[OURFS_V7_SECTOR];
    if (read_block(v,extent,sector)!=FS_OK) { return FS_IO; }
    enum fs_result r;
    if (same(sector,idx_magic,sizeof(idx_magic))) {
        if (!file_blocks) { return FS_CORRUPT; }
        r=validate_index_node(v,bitmap,shared,sector,0,file_blocks,false,0,false);
    } else {
        uint64_t prior_end=0,walked=0;
        for (;;) {
            if (++walked>v->blocks) { return FS_CORRUPT; }
            r=validate_leaf_sector(v,bitmap,shared,sector,prior_end,file_blocks,false,&prior_end);
            if (r!=FS_OK) { return r; }
            uint64_t next=get64(sector);
            if (!next) { break; }
            if (next<v->data || next>=v->blocks) { return FS_CORRUPT; }
            if (!shared && !set_bit(bitmap,next)) { return FS_CORRUPT; }
            if (read_block(v,next,sector)!=FS_OK) { return FS_IO; }
        }
    }
    /* Only record extent head as a valid reflink root after its entire subtree passed verification. */
    if (r==FS_OK && leaves && !shared) { (void)set_bit(leaves,extent); }
    return r;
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

static void set_parent_entry(unsigned char *parents,unsigned inode,unsigned value)
{
    parents[2*(inode-1)]=(unsigned char)value;
    parents[2*(inode-1)+1]=(unsigned char)(value>>8);
}

static bool owner_fields_valid(const struct ourfs_v7_volume *v,const unsigned char *inode)
{
    uint64_t mode=get64(inode+INODE_MODE),uid=get64(inode+INODE_UID),gid=get64(inode+INODE_GID);
    if (!mode) { return !uid && !gid; }
    return (v->features&OURFS_V7_OWNERS) && (mode&MODE_PRESENT) &&
        !(mode&~(uint64_t)(MODE_PRESENT|0777)) && uid<=UINT32_MAX && gid<=UINT32_MAX;
}

static unsigned inode_mode(const unsigned char *inode)
{
    uint64_t stored=get64(inode+INODE_MODE);
    return stored ? (unsigned)(stored&0777) : get64(inode)==V7_DIRECTORY ? 0777 : 0666;
}

static bool allows(const struct ourfs_v7_volume *v,const unsigned char *inode,unsigned bits)
{
    if (!v->uid || !(v->features&OURFS_V7_OWNERS)) { return true; }
    unsigned shift=v->uid==get64(inode+INODE_UID) ? 0 : v->gid==get64(inode+INODE_GID) ? 3 : 6;
    unsigned requested=bits>>shift;
    return (inode_mode(inode)&requested)==requested;
}

enum fs_result ourfs_v7_validate(const struct ourfs_v7_volume *v,void *workspace,size_t capacity)
{
    if (!v || !v->device || !workspace) { return FS_BAD_ARGUMENT; }
    unsigned char root[OURFS_V7_SECTOR];
    if (read_block(v,v->inodes,root)!=FS_OK) { return FS_IO; }
    if (!same(root+INODE_STAGE_ORIGIN,empty,8) ||
        get64(root+ROOT_STAGE_ROOT) || get64(root+ROOT_STAGE_PARENT) ||
        get64(root+ROOT_STAGE_SOURCE) || get64(root+ROOT_STAGE_CURSOR)) { return FS_CORRUPT; }
    uint64_t ext_blocks=get64(root+ROOT_EXT_COUNT);
    if (ext_blocks>max_ext_blocks(v)) { return FS_CORRUPT; }
    unsigned total=v->inode_count+(unsigned)ext_blocks*OURFS_V7_INODE_EXT_SLOTS;
    size_t bytes=(size_t)((v->blocks-1)/8+1);
    unsigned bitmaps=v->features&OURFS_V7_CHECKED ? 2 : 1;
    if (bytes>(SIZE_MAX-total*2u)/bitmaps) { return FS_NO_SPACE; }
    size_t required=bytes*bitmaps+total*2u;
    if (!required || capacity<required) { return FS_NO_SPACE; }

    unsigned char *bits=workspace;
    unsigned char *leaves=v->features&OURFS_V7_CHECKED ? bits+bytes : NULL;
    unsigned char *parents=bits+bytes*(leaves ? 2 : 1);
    memset(bits,0,required);
    for (uint64_t i=0;i<v->data;++i) { (void)set_bit(bits,i); }

    uint64_t ext_indirect=get64(root+ROOT_EXT_INDIRECT);
    if (ext_blocks<=ROOT_DIRECT_EXT) {
        if (ext_indirect) { return FS_CORRUPT; }
    } else {
        if (ext_indirect<v->data || ext_indirect>=v->blocks || !set_bit(bits,ext_indirect)) { return FS_CORRUPT; }
    }
    for (unsigned slot=0;slot<ROOT_DIRECT_EXT;++slot) {
        uint64_t blk=get64(root+ROOT_EXT_DIRECT+slot*8);
        if (slot<ext_blocks) {
            if (blk<v->data || blk>=v->blocks || !set_bit(bits,blk)) { return FS_CORRUPT; }
        } else if (blk) { return FS_CORRUPT; }
    }
    if (ext_blocks>ROOT_DIRECT_EXT) {
        for (unsigned sec=0;sec<OURFS_V7_BLOCK_SECTORS;++sec) {
            unsigned char ind_sec[OURFS_V7_SECTOR];
            if (block_read(v->device,block_lba(v,ext_indirect)+sec,ind_sec)!=BLOCK_OK) { return FS_IO; }
            for (unsigned k=0;k<IND_ENTRIES_PER_SEC;++k) {
                uint64_t slot=ROOT_DIRECT_EXT+(uint64_t)sec*IND_ENTRIES_PER_SEC+k;
                uint64_t blk=get64(ind_sec+k*8);
                if (slot<ext_blocks) {
                    if (blk<v->data || blk>=v->blocks || !set_bit(bits,blk)) { return FS_CORRUPT; }
                } else if (blk) { return FS_CORRUPT; }
            }
        }
    }

    for (unsigned n=1;n<=total;++n) {
        unsigned char inode[OURFS_V7_SECTOR];
        enum fs_result r=inode_at(v,n,inode);
        if (r!=FS_OK) { return r; }
        uint64_t kind=get64(inode),parent=get64(inode+8),length=get64(inode+16),extent=get64(inode+24);
        if (!kind && n!=1) {
            if (!same(inode,empty,sizeof(inode))) { return FS_CORRUPT; }
            continue;
        }
        if ((kind!=V7_REGULAR && kind!=V7_DIRECTORY) || !owner_fields_valid(v,inode) ||
            (n==1 ? kind!=V7_DIRECTORY || parent!=1 || inode[32] :
                    !parent || parent>total || parent==n || !entry_name(inode+32)) ||
            (kind==V7_DIRECTORY && (length || extent))) { return FS_CORRUPT; }
        if (n>1) {
            unsigned char previous[OURFS_V7_SECTOR];
            for (unsigned i=2;i<n;++i) {
                if ((parent_at(parents,i)&PARENT_ID_MASK)!=parent) { continue; }
                r=inode_at(v,i,previous);
                if (r!=FS_OK) { return r; }
                for (unsigned k=0;k<64;++k) {
                    if (inode[32+k]!=previous[32+k]) { break; }
                    if (!inode[32+k]) { return FS_CORRUPT; }
                }
            }
        }
        set_parent_entry(parents,n,(unsigned)parent|(kind==V7_DIRECTORY ? PARENT_DIR_BIT : 0));
        uint64_t file_blocks=length ? (length-1)/V7_BLOCK_BYTES+1 : 0;
        r=file_extents(v,bits,leaves,extent,file_blocks);
        if (r!=FS_OK) { return r; }
    }
    for (unsigned n=2;n<=total;++n) {
        unsigned parent=parent_at(parents,n);
        for (unsigned depth=0;parent && (parent&PARENT_ID_MASK)!=1;++depth) {
            parent=parent_at(parents,parent&PARENT_ID_MASK);
            if (!(parent&PARENT_DIR_BIT) || depth>=total) { return FS_CORRUPT; }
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

static enum fs_result lookup(const struct ourfs_v7_volume *v,const char *path,unsigned *id,unsigned char *inode)
{
    if (!v || !v->inode_count || !path || *path!='/') { return FS_BAD_ARGUMENT; }
    unsigned total=ourfs_v7_total_inodes(v);
    unsigned parent=1;
    enum fs_result r=inode_at(v,1,inode);
    if (r!=FS_OK) { return r; }
    while (*path) {
        while (*path=='/') { ++path; }
        if (!*path) { break; }
        if (get64(inode)!=V7_DIRECTORY) { return FS_NOT_DIR; }
        if (!allows(v,inode,0100)) { return FS_ACCESS; }
        const char *begin=path;
        unsigned bytes=0;
        while (*path && *path!='/') { ++path;++bytes; }
        if (bytes>=64) { return FS_NAME_TOO_LONG; }
        unsigned child=2;
        for (;child<=total;++child) {
            r=inode_at(v,child,inode);
            if (r!=FS_OK) { return r; }
            uint64_t kind=get64(inode);
            if ((kind==V7_REGULAR || kind==V7_DIRECTORY) && get64(inode+8)==parent &&
                !inode[32+bytes] && same(inode+32,(const unsigned char *)begin,bytes)) { break; }
        }
        if (child>total) { return FS_NOT_FOUND; }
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

enum fs_result ourfs_v7_metadata(const struct ourfs_v7_volume *v,const char *path,struct fs_metadata *info)
{
    if (!info) { return FS_BAD_ARGUMENT; }
    unsigned id;
    unsigned char inode[OURFS_V7_SECTOR];
    enum fs_result r=lookup(v,path,&id,inode);
    if (r!=FS_OK) { return r; }
    *info=(struct fs_metadata){.inode=id,.bytes=get64(inode+16),.links=1,
        .mode=inode_mode(inode)|(get64(inode)==V7_DIRECTORY ? FS_MODE_DIR : FS_MODE_FILE),
        .uid=(uint32_t)get64(inode+INODE_UID),.gid=(uint32_t)get64(inode+INODE_GID)};
    return FS_OK;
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
    if (!allows(v,inode,0400)) { return FS_ACCESS; }
    unsigned total=ourfs_v7_total_inodes(v);
    for (unsigned number=2;number<=total;++number) {
        r=inode_at(v,number,inode);
        if (r!=FS_OK) { return r; }
        uint64_t kind=get64(inode);
        if ((kind==V7_REGULAR || kind==V7_DIRECTORY) && get64(inode+8)==id) {
            if (!entry_name(inode+32)) { return FS_CORRUPT; }
            emit((const char *)inode+32,kind==V7_DIRECTORY,(size_t)get64(inode+16),context);
        }
    }
    return FS_OK;
}

static enum fs_result read_leaf_sector(const struct ourfs_v7_volume *v,const unsigned char *leaf,
                                       uint64_t min_logical,uint64_t max_end,bool in_tree,
                                       uint64_t file_blocks,uint64_t length,
                                       uint64_t offset,size_t bytes,unsigned char *output,
                                       uint64_t *prior_inout,bool *done_out)
{
    if (same(leaf,idx_magic,sizeof(idx_magic))) { return FS_CORRUPT; }
    if (in_tree && get64(leaf)!=0) { return FS_CORRUPT; }
    uint64_t entries=get64(leaf+8);
    bool checked=(v->features&OURFS_V7_CHECKED)!=0;
    unsigned step=checked ? V7_CHECKED_ROW : 24;
    if (!entries || entries>(checked ? OURFS_V7_LEAF_ROWS : V7_EXTENTS)) { return FS_CORRUPT; }
    uint64_t prior=in_tree ? min_logical : *prior_inout;
    for (unsigned i=0;i<entries;++i) {
        const unsigned char *row=leaf+16+step*i;
        uint64_t logical=get64(row),physical=get64(row+8),span=get64(row+16);
        if (in_tree && !i && logical!=min_logical) { return FS_CORRUPT; }
        if (!valid_range(logical,span,prior,max_end) ||
            !valid_range(physical,span,v->data,v->blocks) || (checked && span!=1)) { return FS_CORRUPT; }
        prior=logical+span;
        if (logical>(offset+bytes-1)/V7_BLOCK_BYTES) {
            if (done_out) { *done_out=true; }
            *prior_inout=prior;
            return FS_OK;
        }
        if (prior<=offset/V7_BLOCK_BYTES) { continue; }
        uint64_t first=logical*V7_BLOCK_BYTES;
        uint64_t at=offset>first ? offset : first;
        uint64_t end=prior==file_blocks ? length : prior*V7_BLOCK_BYTES;
        if (end>offset+bytes) { end=offset+bytes; }
        if (checked) {
            enum fs_result r=checked_block_slice(v,physical,row+24,true,first,at,end,output,offset);
            if (r!=FS_OK) { return r; }
            continue;
        }
        uint64_t sec_at=at;
        while (sec_at<end) {
            unsigned char sector[OURFS_V7_SECTOR];
            uint64_t relative=sec_at-first;
            unsigned within=(unsigned)(relative%OURFS_V7_SECTOR);
            size_t n=OURFS_V7_SECTOR-within;
            if (n>end-sec_at) { n=(size_t)(end-sec_at); }
            if (block_read(v->device,block_lba(v,physical)+relative/OURFS_V7_SECTOR,sector)!=BLOCK_OK) { return FS_IO; }
            memcpy(output+(size_t)(sec_at-offset),sector+within,n);sec_at+=n;
        }
    }
    *prior_inout=prior;
    return FS_OK;
}

static enum fs_result read_index_tree(const struct ourfs_v7_volume *v,const unsigned char *sector,
                                      uint64_t file_blocks,uint64_t length,uint64_t offset,size_t bytes,
                                      unsigned char *output,uint64_t expected_first,uint64_t max_end,
                                      bool check_first,uint64_t expected_level,bool check_level)
{
    unsigned level=0,count=0;
    enum fs_result r=parse_index_header(v,sector,expected_first,max_end,check_first,
                                        expected_level,check_level,&level,&count);
    if (r!=FS_OK) { return r; }
    bool checked=(v->features&OURFS_V7_CHECKED)!=0;
    uint64_t req_first=offset/V7_BLOCK_BYTES,req_last=(offset+bytes-1)/V7_BLOCK_BYTES;
    for (unsigned i=0;i<count;++i) {
        const unsigned char *row=sector+V7_INDEX_HDR+i*V7_INDEX_ROW;
        uint64_t c_first=get64(row),c_blk=get64(row+8);
        uint64_t c_end=i+1<count ? get64(row+V7_INDEX_ROW) : max_end;
        if (c_end<=req_first || c_first>req_last) { continue; }
        unsigned char child[OURFS_V7_SECTOR];
        if (read_block(v,c_blk,child)!=FS_OK) { return FS_IO; }
        if (checked) {
            unsigned char dig[32];
            hash_sector(child,dig);
            if (!same(dig,row+16,sizeof(dig))) { return FS_CORRUPT; }
        }
        if (level==1) {
            uint64_t ignored=c_first;
            bool done=false;
            r=read_leaf_sector(v,child,c_first,c_end,true,file_blocks,length,offset,bytes,output,&ignored,&done);
        } else {
            r=read_index_tree(v,child,file_blocks,length,offset,bytes,output,c_first,c_end,true,level-1,true);
        }
        if (r!=FS_OK) { return r; }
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
    if (!allows(v,inode,0400)) { return FS_ACCESS; }
    uint64_t length=get64(inode+16),extent=get64(inode+24);
    if (offset>=length || !capacity) { return FS_OK; }
    size_t bytes=length-offset<capacity ? (size_t)(length-offset) : capacity;
    unsigned char *output=buffer;
    memset(output,0,bytes);
    if (!extent) { *count=bytes;return FS_OK; }
    if (extent<v->data || extent>=v->blocks) { return FS_CORRUPT; }
    uint64_t file_blocks=(length-1)/V7_BLOCK_BYTES+1;
    unsigned char root[OURFS_V7_SECTOR];
    if (read_block(v,extent,root)!=FS_OK) { return FS_IO; }
    if (same(root,idx_magic,sizeof(idx_magic))) {
        r=read_index_tree(v,root,file_blocks,length,offset,bytes,output,0,file_blocks,false,0,false);
    } else {
        uint64_t prior=0,walked=0;
        bool done=false;
        for (;;) {
            if (++walked>v->blocks) { r=FS_CORRUPT;break; }
            r=read_leaf_sector(v,root,0,file_blocks,false,file_blocks,length,offset,bytes,output,&prior,&done);
            if (r!=FS_OK || done) { break; }
            extent=get64(root);
            if (!extent) { break; }
            if (extent<v->data || extent>=v->blocks) { r=FS_CORRUPT;break; }
            if (read_block(v,extent,root)!=FS_OK) { r=FS_IO;break; }
        }
    }
    if (r!=FS_OK) { memset(output,0,bytes);return r; }
    *count=bytes;return FS_OK;
}

static enum fs_result mutation_begin(const struct ourfs_v7_volume *v,struct ourfs_v7_mutation *work)
{
    if (!v || !work || !v->device) { return FS_BAD_ARGUMENT; }
    if (!(v->features&OURFS_V7_CHECKED) || !v->device->write || !v->device->flush) { return FS_READ_ONLY; }
    bool pending;
    enum fs_result r=ourfs_v7_check(&v->journal,&pending);
    if (r!=FS_OK) { return r; }
    if (pending) { return FS_BUSY; }
    unsigned char root[OURFS_V7_SECTOR];
    if (read_block(v,v->inodes,root)!=FS_OK) { return FS_IO; }
    if (get64(root+ROOT_STAGE_ROOT) || get64(root+ROOT_STAGE_PARENT) ||
        get64(root+ROOT_STAGE_SOURCE) || get64(root+ROOT_STAGE_CURSOR)) { return FS_CORRUPT; }
    work->count=0;
    return FS_OK;
}

static enum fs_result allocate_block(const struct ourfs_v7_volume *v,struct ourfs_v7_mutation *work,uint64_t *result)
{
    const uint64_t bits=OURFS_V7_SECTOR*8;
    for (uint64_t base=v->data/bits*bits;base<v->blocks;base+=bits) {
        uint64_t lba=block_lba(v,v->bitmap)+base/bits;
        unsigned char sector[OURFS_V7_SECTOR];
        enum fs_result r=read_sector_staged(v,work,lba,sector);
        if (r!=FS_OK) { return r; }
        uint64_t first=base<v->data ? v->data-base : 0;
        for (uint64_t i=first;i<bits && i<v->blocks-base;++i) {
            unsigned char mask=(unsigned char)(1u<<(i%8));
            if (!(sector[i/8]&mask)) {
                sector[i/8]|=mask;
                *result=base+i;
                return stage(work,lba,sector);
            }
        }
    }
    return FS_NO_SPACE;
}

static enum fs_result free_block(const struct ourfs_v7_volume *v,struct ourfs_v7_mutation *work,uint64_t block)
{
    if (block<v->data || block>=v->blocks) { return FS_CORRUPT; }
    uint64_t byte=block/8,lba=block_lba(v,v->bitmap)+byte/OURFS_V7_SECTOR;
    unsigned char sector[OURFS_V7_SECTOR];
    enum fs_result r=read_sector_staged(v,work,lba,sector);
    if (r!=FS_OK) { return r; }
    unsigned char mask=(unsigned char)(1u<<(block%8));
    byte%=OURFS_V7_SECTOR;
    if (!(sector[byte]&mask)) { return FS_CORRUPT; }
    sector[byte]&=(unsigned char)~mask;
    return stage(work,lba,sector);
}

static enum fs_result expand_inode_table(const struct ourfs_v7_volume *v,struct ourfs_v7_mutation *work,
                                         unsigned *first_new_id)
{
    unsigned char root[OURFS_V7_SECTOR];
    enum fs_result r=read_sector_staged(v,work,block_lba(v,v->inodes),root);
    if (r!=FS_OK) { return r; }
    uint64_t ext=get64(root+ROOT_EXT_COUNT);
    if (ext>=max_ext_blocks(v)) { return FS_NO_NODES; }
    uint64_t ext_blk=0;
    r=allocate_block(v,work,&ext_blk);
    if (r!=FS_OK) { return r; }
    /* Newly allocated block is unreferenced until commit; zero all eight inode sectors directly on media. */
    for (unsigned s=0;s<OURFS_V7_BLOCK_SECTORS;++s) {
        if (block_write(v->device,block_lba(v,ext_blk)+s,empty)!=BLOCK_OK) { return FS_IO; }
    }
    if (ext<ROOT_DIRECT_EXT) {
        put64(root+ROOT_EXT_DIRECT+ext*8,ext_blk);
    } else if (ext==ROOT_DIRECT_EXT) {
        uint64_t ind_blk=0;
        r=allocate_block(v,work,&ind_blk);
        if (r!=FS_OK) { return r; }
        for (unsigned s=1;s<OURFS_V7_BLOCK_SECTORS;++s) {
            if (block_write(v->device,block_lba(v,ind_blk)+s,empty)!=BLOCK_OK) { return FS_IO; }
        }
        unsigned char ind_sec[OURFS_V7_SECTOR]={0};
        put64(ind_sec,ext_blk);
        r=stage(work,block_lba(v,ind_blk),ind_sec);
        if (r!=FS_OK) { return r; }
        put64(root+ROOT_EXT_INDIRECT,ind_blk);
    } else {
        uint64_t ind_blk=get64(root+ROOT_EXT_INDIRECT);
        if (ind_blk<v->data || ind_blk>=v->blocks) { return FS_CORRUPT; }
        uint64_t idx=ext-ROOT_DIRECT_EXT;
        uint64_t sec=idx/IND_ENTRIES_PER_SEC,off=(idx%IND_ENTRIES_PER_SEC)*8;
        unsigned char ind_sec[OURFS_V7_SECTOR];
        r=read_sector_staged(v,work,block_lba(v,ind_blk)+sec,ind_sec);
        if (r!=FS_OK) { return r; }
        put64(ind_sec+off,ext_blk);
        r=stage(work,block_lba(v,ind_blk)+sec,ind_sec);
        if (r!=FS_OK) { return r; }
    }
    put64(root+ROOT_EXT_COUNT,ext+1);
    r=stage(work,block_lba(v,v->inodes),root);
    if (r!=FS_OK) { return r; }
    *first_new_id=v->inode_count+(unsigned)ext*OURFS_V7_INODE_EXT_SLOTS+1;
    return FS_OK;
}

static enum fs_result shrink_inode_table(const struct ourfs_v7_volume *v,struct ourfs_v7_mutation *work)
{
    unsigned char root[OURFS_V7_SECTOR];
    uint64_t root_lba=block_lba(v,v->inodes);
    enum fs_result r=read_sector_staged(v,work,root_lba,root);
    if (r!=FS_OK) { return r; }
    uint64_t ext=get64(root+ROOT_EXT_COUNT);
    if (ext>max_ext_blocks(v)) { return FS_CORRUPT; }
    while (ext) {
        uint64_t slot=ext-1,ext_blk=0;
        r=ext_slot_block_mut(v,work,root,slot,&ext_blk);
        if (r!=FS_OK) { return r; }
        for (unsigned s=0;s<OURFS_V7_BLOCK_SECTORS;++s) {
            unsigned char sec[OURFS_V7_SECTOR];
            r=read_sector_staged(v,work,block_lba(v,ext_blk)+s,sec);
            if (r!=FS_OK) { return r; }
            if (!same(sec,empty,sizeof(sec))) { return FS_OK; }
        }
        uint64_t bmap_lba=block_lba(v,v->bitmap)+(ext_blk/8)/OURFS_V7_SECTOR;
        unsigned needed=(!staged(work,bmap_lba) ? 1u : 0u)+(!staged(work,root_lba) ? 1u : 0u);
        if (slot==ROOT_DIRECT_EXT) {
            uint64_t ind=get64(root+ROOT_EXT_INDIRECT);
            uint64_t ind_bmap=block_lba(v,v->bitmap)+(ind/8)/OURFS_V7_SECTOR;
            if (ind_bmap!=bmap_lba && !staged(work,ind_bmap)) { ++needed; }
        } else if (slot>ROOT_DIRECT_EXT) {
            uint64_t ind=get64(root+ROOT_EXT_INDIRECT);
            uint64_t ind_lba=block_lba(v,ind)+(slot-ROOT_DIRECT_EXT)/IND_ENTRIES_PER_SEC;
            if (!staged(work,ind_lba)) { ++needed; }
        }
        if (work->count+needed>OURFS_V7_MUTATION_EDITS) { return FS_OK; }
        r=free_block(v,work,ext_blk);
        if (r!=FS_OK) { return r; }
        if (slot<ROOT_DIRECT_EXT) {
            put64(root+ROOT_EXT_DIRECT+slot*8,0);
        } else if (slot==ROOT_DIRECT_EXT) {
            uint64_t ind=get64(root+ROOT_EXT_INDIRECT);
            r=free_block(v,work,ind);
            if (r!=FS_OK) { return r; }
            put64(root+ROOT_EXT_INDIRECT,0);
        } else {
            uint64_t ind=get64(root+ROOT_EXT_INDIRECT);
            uint64_t idx=slot-ROOT_DIRECT_EXT;
            uint64_t ind_lba=block_lba(v,ind)+idx/IND_ENTRIES_PER_SEC;
            unsigned char ind_sec[OURFS_V7_SECTOR];
            r=read_sector_staged(v,work,ind_lba,ind_sec);
            if (r!=FS_OK) { return r; }
            put64(ind_sec+(idx%IND_ENTRIES_PER_SEC)*8,0);
            r=stage(work,ind_lba,ind_sec);
            if (r!=FS_OK) { return r; }
        }
        --ext;
        put64(root+ROOT_EXT_COUNT,ext);
        r=stage(work,root_lba,root);
        if (r!=FS_OK) { return r; }
    }
    return FS_OK;
}

static enum fs_result alloc_inode_mut(const struct ourfs_v7_volume *v,struct ourfs_v7_mutation *work,unsigned *id_out)
{
    unsigned total=total_inodes_mut(v,work);
    unsigned char sector[OURFS_V7_SECTOR];
    for (unsigned number=2;number<=total;++number) {
        enum fs_result r=inode_at_mut(v,work,number,sector);
        if (r!=FS_OK) { return r; }
        if (same(sector,empty,sizeof(sector))) { *id_out=number;return FS_OK; }
    }
    return expand_inode_table(v,work,id_out);
}

static enum fs_result release_leaf_chain(const struct ourfs_v7_volume *v,struct ourfs_v7_mutation *work,
                                         uint64_t leaf,bool in_tree)
{
    unsigned char sector[OURFS_V7_SECTOR];
    uint64_t logical=0;
    while (leaf) {
        if (leaf<v->data || leaf>=v->blocks) { return FS_CORRUPT; }
        if (read_block(v,leaf,sector)!=FS_OK) { return FS_IO; }
        if (same(sector,idx_magic,sizeof(idx_magic))) { return FS_CORRUPT; }
        if (in_tree && get64(sector)!=0) { return FS_CORRUPT; }
        uint64_t entries=get64(sector+8);
        if (!entries || entries>OURFS_V7_LEAF_ROWS) { return FS_CORRUPT; }
        for (unsigned i=0;i<entries;++i) {
            const unsigned char *row=sector+16+i*V7_CHECKED_ROW;
            uint64_t first=get64(row);
            if (first<logical || first==UINT64_MAX || get64(row+16)!=1) { return FS_CORRUPT; }
            logical=first+1;
            enum fs_result r=free_block(v,work,get64(row+8));
            if (r!=FS_OK) { return r; }
        }
        enum fs_result r=free_block(v,work,leaf);
        if (r!=FS_OK) { return r; }
        leaf=get64(sector);
    }
    return FS_OK;
}

static enum fs_result release_index_node(const struct ourfs_v7_volume *v,struct ourfs_v7_mutation *work,
                                         uint64_t node_blk,uint64_t expected_level,bool check_level)
{
    uint64_t children[OURFS_V7_INDEX_ROWS];
    unsigned level=0,count=0;
    {
        unsigned char sector[OURFS_V7_SECTOR];
        if (node_blk<v->data || node_blk>=v->blocks) { return FS_CORRUPT; }
        if (read_block(v,node_blk,sector)!=FS_OK) { return FS_IO; }
        enum fs_result r=parse_index_header(v,sector,0,UINT64_MAX,false,
                                            expected_level,check_level,&level,&count);
        if (r!=FS_OK) { return r; }
        for (unsigned i=0;i<count;++i) {
            children[i]=get64(sector+V7_INDEX_HDR+i*V7_INDEX_ROW+8);
        }
    }
    for (unsigned i=0;i<count;++i) {
        enum fs_result r=level==1 ? release_leaf_chain(v,work,children[i],true) :
                                    release_index_node(v,work,children[i],level-1,true);
        if (r!=FS_OK) { return r; }
    }
    return free_block(v,work,node_blk);
}

static enum fs_result release_file(const struct ourfs_v7_volume *v,struct ourfs_v7_mutation *work,
                                   unsigned owner,uint64_t root_blk)
{
    if (!root_blk) { return FS_OK; }
    if (root_blk<v->data || root_blk>=v->blocks) { return FS_CORRUPT; }
    unsigned char sector[OURFS_V7_SECTOR];
    unsigned total=total_inodes_mut(v,work);
    for (unsigned i=2;i<=total;++i) {
        if (i==owner) { continue; }
        enum fs_result r=inode_at_mut(v,work,i,sector);
        if (r!=FS_OK) { return r; }
        uint64_t kind=get64(sector);
        if ((kind==V7_REGULAR || kind==V7_STAGED_REGULAR) && get64(sector+24)==root_blk) { return FS_OK; }
    }
    if (read_block(v,root_blk,sector)!=FS_OK) { return FS_IO; }
    return same(sector,idx_magic,sizeof(idx_magic)) ?
        release_index_node(v,work,root_blk,0,false) :
        release_leaf_chain(v,work,root_blk,false);
}

static enum fs_result parent_and_name(const struct ourfs_v7_volume *v,const char *path,unsigned *parent,
                                       unsigned char name[64])
{
    if (!path || *path!='/') { return FS_BAD_ARGUMENT; }
    char directory[RAMFS_PATH_MAX];
    size_t end=0,last=0;
    while (path[end] && end<sizeof(directory)-1) {
        if (path[end]=='/') { last=end; }
        ++end;
    }
    if (path[end]) { return FS_PATH_TOO_LONG; }
    if (end<=last+1 || end-last-1>=64) { return FS_BAD_ARGUMENT; }
    size_t length=end-last-1;
    memset(name,0,64);memcpy(name,path+last+1,length);
    if (!entry_name(name)) { return FS_BAD_ARGUMENT; }
    size_t bytes=last ? last : 1;
    memcpy(directory,path,bytes);directory[bytes]=0;
    unsigned char inode[OURFS_V7_SECTOR];
    enum fs_result r=lookup(v,directory,parent,inode);
    if (r!=FS_OK) { return r; }
    if (get64(inode)!=V7_DIRECTORY) { return FS_NOT_DIR; }
    return allows(v,inode,0300) ? FS_OK : FS_ACCESS;
}

static enum fs_result new_inode(const struct ourfs_v7_volume *v,struct ourfs_v7_mutation *work,
                                 const char *path,unsigned kind,unsigned *id,unsigned char *inode)
{
    unsigned parent;
    unsigned char name[64];
    enum fs_result r=parent_and_name(v,path,&parent,name);
    if (r!=FS_OK) { return r; }
    r=alloc_inode_mut(v,work,id);
    if (r!=FS_OK) { return r; }
    memset(inode,0,OURFS_V7_SECTOR);
    put64(inode,kind);put64(inode+8,parent);memcpy(inode+32,name,sizeof(name));
    if (v->features&OURFS_V7_OWNERS) {
        unsigned mode=kind==V7_DIRECTORY ? 0777 : 0666;
        put64(inode+INODE_MODE,MODE_PRESENT|(mode&~v->umask));
        put64(inode+INODE_UID,v->uid);put64(inode+INODE_GID,v->gid);
    }
    return FS_OK;
}

static enum fs_result publish_inode(const struct ourfs_v7_volume *v,struct ourfs_v7_mutation *work,
                                    unsigned id,const unsigned char *inode)
{
    uint64_t lba=0;
    enum fs_result r=inode_lba_mut(v,work,id,&lba);
    if (r!=FS_OK) { return r; }
    r=stage(work,lba,inode);
    return r==FS_OK ? ourfs_v7_commit(&v->journal,work->edits,work->count) : r;
}

static uint64_t subtree_span(unsigned level)
{
    uint64_t span=OURFS_V7_LEAF_ROWS;
    for (unsigned i=0;i<level;++i) { span*=OURFS_V7_INDEX_ROWS; }
    return span;
}

static enum fs_result build_tree_node(const struct ourfs_v7_volume *v,struct ourfs_v7_mutation *work,
                                      const char *path,const struct ourfs_v7_volume *for_copy,
                                      uint64_t size,uint64_t offset,const void *payload,size_t bytes,
                                      bool preserve,unsigned begin_row,unsigned end_row,unsigned level,
                                      uint64_t *blk_out,unsigned char *digest_out)
{
    if (!level) {
        uint64_t leaf_blk=0;
        enum fs_result r=allocate_block(v,work,&leaf_blk);
        if (r!=FS_OK) { return r; }
        unsigned char leaf[OURFS_V7_SECTOR]={0};
        put64(leaf,0);put64(leaf+8,end_row-begin_row);
        for (unsigned i=begin_row;i<end_row;++i) {
            uint64_t physical,at=(uint64_t)i*V7_BLOCK_BYTES,end=at+V7_BLOCK_BYTES;
            r=allocate_block(v,work,&physical);
            if (r!=FS_OK) { return r; }
            memset(work->block,0,sizeof(work->block));
            if (end>size) { end=size; }
            if (preserve) {
                size_t got;
                r=ourfs_v7_read(for_copy,path,at,work->block,(size_t)(end-at),&got);
                if (r!=FS_OK) { return r; }
            }
            uint64_t a=at>offset ? at : offset,b=end<offset+bytes ? end : offset+bytes;
            if (b>a) {
                memcpy(work->block+(size_t)(a-at),(const unsigned char *)payload+(size_t)(a-offset),(size_t)(b-a));
            }
            unsigned char *row=leaf+16+(i-begin_row)*V7_CHECKED_ROW;
            put64(row,i);put64(row+8,physical);put64(row+16,1);
            struct sha256 hash;
            sha256_init(&hash);sha256_update(&hash,work->block,sizeof(work->block));sha256_final(&hash,row+24);
            for (unsigned s=0;s<OURFS_V7_BLOCK_SECTORS;++s) {
                if (block_write(v->device,block_lba(v,physical)+s,work->block+s*OURFS_V7_SECTOR)!=BLOCK_OK) {
                    return FS_IO;
                }
            }
        }
        if (block_write(v->device,block_lba(v,leaf_blk),leaf)!=BLOCK_OK) { return FS_IO; }
        if (digest_out) { hash_sector(leaf,digest_out); }
        *blk_out=leaf_blk;
        return FS_OK;
    }
    uint64_t node_blk=0;
    enum fs_result r=allocate_block(v,work,&node_blk);
    if (r!=FS_OK) { return r; }
    unsigned char node[OURFS_V7_SECTOR]={0};
    memcpy(node,idx_magic,sizeof(idx_magic));
    put64(node+8,level);
    unsigned step=(unsigned)subtree_span(level-1),count=0;
    for (unsigned cur=begin_row;cur<end_row;cur+=step) {
        unsigned c_end=cur+step<end_row ? cur+step : end_row;
        uint64_t c_blk=0;
        unsigned char c_dig[32];
        r=build_tree_node(v,work,path,for_copy,size,offset,payload,bytes,preserve,cur,c_end,level-1,&c_blk,c_dig);
        if (r!=FS_OK) { return r; }
        unsigned char *row=node+V7_INDEX_HDR+count*V7_INDEX_ROW;
        put64(row,cur);put64(row+8,c_blk);memcpy(row+16,c_dig,sizeof(c_dig));
        ++count;
    }
    put64(node+16,count);
    if (block_write(v->device,block_lba(v,node_blk),node)!=BLOCK_OK) { return FS_IO; }
    if (digest_out) { hash_sector(node,digest_out); }
    *blk_out=node_blk;
    return FS_OK;
}

enum fs_result ourfs_v7_replace(const struct ourfs_v7_volume *v,struct ourfs_v7_mutation *work,const char *path,
    uint64_t size,uint64_t offset,const void *payload,size_t bytes,bool preserve)
{
    if (size>OURFS_V7_WRITE_MAX) { return FS_FILE_TOO_LARGE; }
    if (offset>size || bytes>size-offset || (bytes && !payload)) { return FS_BAD_ARGUMENT; }
    enum fs_result r=mutation_begin(v,work);
    if (r!=FS_OK) { return r; }
    unsigned id;
    unsigned char inode[OURFS_V7_SECTOR];
    r=lookup(v,path,&id,inode);
    bool creating=r==FS_NOT_FOUND && !preserve;
    if (creating) { r=new_inode(v,work,path,V7_REGULAR,&id,inode); }
    if (r!=FS_OK) { return r; }
    if (get64(inode)!=V7_REGULAR) { return FS_IS_DIR; }
    if (!creating && !allows(v,inode,0200)) { return FS_ACCESS; }
    struct ourfs_v7_volume for_copy=*v;
    for_copy.uid=0; /* Internal read preserves untouched bytes on a write-only descriptor. */
    unsigned count=(unsigned)((size+V7_BLOCK_BYTES-1)/V7_BLOCK_BYTES);
    uint64_t first=0;
    if (count) {
        unsigned level=0;
        while (level<=OURFS_V7_TREE_MAX_LEVEL && count>subtree_span(level)) { ++level; }
        if (level>OURFS_V7_TREE_MAX_LEVEL) { return FS_FILE_TOO_LARGE; }
        /* Write new data/leaf/index blocks before freeing old extents or committing the inode. */
        r=build_tree_node(v,work,path,&for_copy,size,offset,payload,bytes,preserve,0,count,level,&first,NULL);
        if (r!=FS_OK) { return r; }
    }
    r=release_file(v,work,id,get64(inode+24));
    if (r!=FS_OK) { return r; }
    put64(inode+16,size);put64(inode+24,first);
    return publish_inode(v,work,id,inode);
}

enum fs_result ourfs_v7_mkdir(const struct ourfs_v7_volume *v,struct ourfs_v7_mutation *work,const char *path)
{
    enum fs_result r=mutation_begin(v,work);
    if (r!=FS_OK) { return r; }
    unsigned id;
    unsigned char inode[OURFS_V7_SECTOR];
    r=lookup(v,path,&id,inode);
    if (r!=FS_NOT_FOUND) { return r==FS_OK ? FS_EXISTS : r; }
    r=new_inode(v,work,path,V7_DIRECTORY,&id,inode);
    return r==FS_OK ? publish_inode(v,work,id,inode) : r;
}

enum fs_result ourfs_v7_chmod(const struct ourfs_v7_volume *v,struct ourfs_v7_mutation *work,
                              const char *path,unsigned mode)
{
    if (!(v->features&OURFS_V7_OWNERS)) { return FS_UNSUPPORTED; }
    if (mode>0777) { return FS_BAD_ARGUMENT; }
    enum fs_result r=mutation_begin(v,work);
    if (r!=FS_OK) { return r; }
    unsigned id;
    unsigned char inode[OURFS_V7_SECTOR];
    r=lookup(v,path,&id,inode);
    if (r!=FS_OK) { return r; }
    if (v->uid && v->uid!=get64(inode+INODE_UID)) { return FS_ACCESS; }
    put64(inode+INODE_MODE,MODE_PRESENT|mode);
    return publish_inode(v,work,id,inode);
}

enum fs_result ourfs_v7_chown(const struct ourfs_v7_volume *v,struct ourfs_v7_mutation *work,
                              const char *path,unsigned uid,unsigned gid)
{
    if (!(v->features&OURFS_V7_OWNERS)) { return FS_UNSUPPORTED; }
    if (v->uid) { return FS_ACCESS; }
    enum fs_result r=mutation_begin(v,work);
    if (r!=FS_OK) { return r; }
    unsigned id;
    unsigned char inode[OURFS_V7_SECTOR];
    r=lookup(v,path,&id,inode);
    if (r!=FS_OK) { return r; }
    put64(inode+INODE_MODE,MODE_PRESENT|inode_mode(inode));
    put64(inode+INODE_UID,uid);
    put64(inode+INODE_GID,gid);
    return publish_inode(v,work,id,inode);
}

static enum fs_result may_remove(const struct ourfs_v7_volume *v,const unsigned char *inode)
{
    if (!v->uid) { return FS_OK; }
    unsigned char parent[OURFS_V7_SECTOR];
    enum fs_result r=inode_at(v,(unsigned)get64(inode+8),parent);
    if (r!=FS_OK) { return r; }
    return allows(v,parent,0300) ? FS_OK : FS_ACCESS;
}

enum fs_result ourfs_v7_unlink(const struct ourfs_v7_volume *v,struct ourfs_v7_mutation *work,const char *path,bool directory)
{
    enum fs_result r=mutation_begin(v,work);
    if (r!=FS_OK) { return r; }
    unsigned id;
    unsigned char inode[OURFS_V7_SECTOR];
    r=lookup(v,path,&id,inode);
    if (r!=FS_OK) { return r; }
    if (id==1) { return FS_BUSY; }
    r=may_remove(v,inode);
    if (r!=FS_OK) { return r; }
    if (directory!=(get64(inode)==V7_DIRECTORY)) { return directory ? FS_NOT_DIR : FS_IS_DIR; }
    unsigned total=total_inodes_mut(v,work);
    if (directory) {
        for (unsigned i=2;i<=total;++i) {
            r=inode_at_mut(v,work,i,inode);
            if (r!=FS_OK) { return r; }
            if (get64(inode) && get64(inode+8)==id) { return FS_NOT_EMPTY; }
        }
    } else {
        r=release_file(v,work,id,get64(inode+24));
        if (r!=FS_OK) { return r; }
    }
    uint64_t lba=0;
    r=inode_lba_mut(v,work,id,&lba);
    if (r!=FS_OK) { return r; }
    r=stage(work,lba,empty);
    if (r!=FS_OK) { return r; }
    r=shrink_inode_table(v,work);
    return r==FS_OK ? ourfs_v7_commit(&v->journal,work->edits,work->count) : r;
}

enum fs_result ourfs_v7_rename(const struct ourfs_v7_volume *v,struct ourfs_v7_mutation *work,
                              const char *from,const char *to,bool replace)
{
    enum fs_result r=mutation_begin(v,work);
    if (r!=FS_OK) { return r; }
    unsigned id,target=0,parent;
    unsigned char inode[OURFS_V7_SECTOR],other[OURFS_V7_SECTOR],name[64];
    r=lookup(v,from,&id,inode);
    if (r!=FS_OK) { return r; }
    if (id==1) { return FS_BUSY; }
    r=may_remove(v,inode);
    if (r!=FS_OK) { return r; }
    r=parent_and_name(v,to,&parent,name);
    if (r!=FS_OK) { return r; }
    r=lookup(v,to,&target,other);
    bool replacing=false;
    if (r==FS_OK) {
        if (target==id) { return FS_OK; }
        if (!replace) { return FS_EXISTS; }
        if (get64(other)==V7_DIRECTORY || get64(inode)==V7_DIRECTORY) { return FS_UNSUPPORTED; }
        r=release_file(v,work,target,get64(other+24));
        if (r!=FS_OK) { return r; }
        uint64_t target_lba=0;
        r=inode_lba_mut(v,work,target,&target_lba);
        if (r!=FS_OK) { return r; }
        r=stage(work,target_lba,empty);
        if (r!=FS_OK) { return r; }
        replacing=true;
    } else if (r!=FS_NOT_FOUND) { return r; }
    unsigned total=total_inodes_mut(v,work);
    for (unsigned ancestor=parent,depth=0;ancestor!=1;++depth) {
        if (ancestor==id) { return FS_BAD_ARGUMENT; }
        if (!ancestor || ancestor>total || depth>=total) { return FS_CORRUPT; }
        r=inode_at_mut(v,work,ancestor,other);
        if (r!=FS_OK) { return r; }
        if (get64(other)!=V7_DIRECTORY) { return FS_CORRUPT; }
        ancestor=(unsigned)get64(other+8);
    }
    put64(inode+8,parent);memcpy(inode+32,name,sizeof(name));
    uint64_t lba=0;
    r=inode_lba_mut(v,work,id,&lba);
    if (r!=FS_OK) { return r; }
    r=stage(work,lba,inode);
    if (r!=FS_OK) { return r; }
    if (replacing) {
        r=shrink_inode_table(v,work);
        if (r!=FS_OK) { return r; }
    }
    return ourfs_v7_commit(&v->journal,work->edits,work->count);
}

enum fs_result ourfs_v7_reflink(const struct ourfs_v7_volume *v,struct ourfs_v7_mutation *work,
                               const char *from,const char *to)
{
    enum fs_result r=mutation_begin(v,work);
    if (r!=FS_OK) { return r; }
    unsigned id;
    unsigned char inode[OURFS_V7_SECTOR];
    r=lookup(v,from,&id,inode);
    if (r!=FS_OK) { return r; }
    if (get64(inode)!=V7_REGULAR) { return FS_IS_DIR; }
    if (!allows(v,inode,0400)) { return FS_ACCESS; }
    uint64_t size=get64(inode+16),leaf=get64(inode+24);
    r=lookup(v,to,&id,inode);
    if (r!=FS_NOT_FOUND) { return r==FS_OK ? FS_EXISTS : r; }
    r=new_inode(v,work,to,V7_REGULAR,&id,inode);
    if (r!=FS_OK) { return r; }
    put64(inode+16,size);put64(inode+24,leaf);
    return publish_inode(v,work,id,inode);
}

static enum fs_result flush_work(const struct ourfs_v7_volume *v,struct ourfs_v7_mutation *work)
{
    if (!work->count) { return FS_OK; }
    enum fs_result r=ourfs_v7_commit(&v->journal,work->edits,work->count);
    work->count=0;
    return r;
}

static enum fs_result abort_staged_snapshot(const struct ourfs_v7_volume *v,struct ourfs_v7_mutation *work)
{
    work->count=0;
    unsigned total=total_inodes_mut(v,work);
    unsigned char inode[OURFS_V7_SECTOR];
    for (unsigned n=2;n<=total;++n) {
        enum fs_result r=inode_at_mut(v,work,n,inode);
        if (r!=FS_OK) { return r; }
        uint64_t kind=get64(inode);
        if (kind!=V7_STAGED_REGULAR && kind!=V7_STAGED_DIRECTORY) { continue; }
        uint64_t lba=0;
        r=inode_lba_mut(v,work,n,&lba);
        if (r!=FS_OK) { return r; }
        r=stage(work,lba,empty);
        if (r!=FS_OK) { return r; }
        if (work->count>=OURFS_V7_MUTATION_EDITS-4) {
            r=flush_work(v,work);
            if (r!=FS_OK) { return r; }
        }
    }
    enum fs_result r=flush_work(v,work);
    if (r!=FS_OK) { return r; }
    for (;;) {
        unsigned before=total_inodes_mut(v,work);
        r=shrink_inode_table(v,work);
        if (r!=FS_OK) { return r; }
        unsigned after=total_inodes_mut(v,work);
        if (after==before) { break; }
        r=flush_work(v,work);
        if (r!=FS_OK) { return r; }
    }
    if (work->count>=OURFS_V7_MUTATION_EDITS) {
        r=flush_work(v,work);
        if (r!=FS_OK) { return r; }
    }
    unsigned char root[OURFS_V7_SECTOR];
    r=read_sector_staged(v,work,block_lba(v,v->inodes),root);
    if (r!=FS_OK) { return r; }
    memset(root+ROOT_STAGE_ROOT,0,32);
    r=stage(work,block_lba(v,v->inodes),root);
    if (r!=FS_OK) { return r; }
    return flush_work(v,work);
}

static void init_staged_inode(unsigned char *dst,const unsigned char *src,unsigned kind,
                              unsigned parent,unsigned orig_id,const unsigned char *name_override)
{
    memcpy(dst,src,OURFS_V7_SECTOR);
    memset(dst+INODE_STAGE_ORIGIN,0,OURFS_V7_SECTOR-INODE_STAGE_ORIGIN);
    put64(dst,kind);
    put64(dst+8,parent);
    if (name_override) { memcpy(dst+32,name_override,64); }
    put64(dst+INODE_STAGE_ORIGIN,orig_id);
    if (kind==V7_STAGED_DIRECTORY) {
        put64(dst+INODE_STAGE_DONE,0);
        put64(dst+INODE_STAGE_CURSOR,2);
    }
}

static enum fs_result snapshot_staged(const struct ourfs_v7_volume *v,struct ourfs_v7_mutation *work,
                                      unsigned source,unsigned parent,const unsigned char name[64],
                                      unsigned initial_total)
{
    unsigned stage_root_id=0;
    enum fs_result r=alloc_inode_mut(v,work,&stage_root_id);
    if (r!=FS_OK) { return r; }
    unsigned char src_inode[OURFS_V7_SECTOR],cloned[OURFS_V7_SECTOR],root[OURFS_V7_SECTOR];
    r=inode_at_mut(v,work,source,src_inode);
    if (r!=FS_OK) { return r; }
    /* Keep staging_root detached (parent=0) so scans and lookup cannot traverse it before final promotion. */
    init_staged_inode(cloned,src_inode,V7_STAGED_DIRECTORY,0,source,name);
    uint64_t stage_lba=0;
    r=inode_lba_mut(v,work,stage_root_id,&stage_lba);
    if (r!=FS_OK) { return r; }
    r=stage(work,stage_lba,cloned);
    if (r!=FS_OK) { return r; }

    r=read_sector_staged(v,work,block_lba(v,v->inodes),root);
    if (r!=FS_OK) { return r; }
    put64(root+ROOT_STAGE_ROOT,stage_root_id);
    put64(root+ROOT_STAGE_PARENT,parent);
    put64(root+ROOT_STAGE_SOURCE,source);
    put64(root+ROOT_STAGE_CURSOR,0);
    r=stage(work,block_lba(v,v->inodes),root);
    if (r!=FS_OK) { return r; }
    r=flush_work(v,work);
    if (r!=FS_OK) { return r; }

    for (;;) {
        unsigned cur_total=total_inodes_mut(v,work);
        unsigned d_id=0;
        unsigned char d_inode[OURFS_V7_SECTOR];
        for (unsigned n=2;n<=cur_total;++n) {
            r=inode_at_mut(v,work,n,d_inode);
            if (r!=FS_OK) { return r; }
            if (get64(d_inode)==V7_STAGED_DIRECTORY && !get64(d_inode+INODE_STAGE_DONE)) {
                d_id=n;break;
            }
        }
        if (!d_id) { break; }
        unsigned d_orig=(unsigned)get64(d_inode+INODE_STAGE_ORIGIN);
        unsigned c_start=(unsigned)get64(d_inode+INODE_STAGE_CURSOR);
        if (c_start<2) { c_start=2; }
        for (unsigned c_orig=c_start;c_orig<=initial_total;++c_orig) {
            r=inode_at_mut(v,work,c_orig,src_inode);
            if (r!=FS_OK) { return r; }
            uint64_t ckind=get64(src_inode);
            if ((ckind!=V7_REGULAR && ckind!=V7_DIRECTORY) || get64(src_inode+8)!=d_orig) { continue; }
            /* Reserve 6 edits: max 4 for inode expansion + 1 cloned child + 1 cursor flush. */
            if (work->count>=OURFS_V7_MUTATION_EDITS-6) {
                put64(d_inode+INODE_STAGE_CURSOR,c_orig);
                uint64_t d_lba=0;
                r=inode_lba_mut(v,work,d_id,&d_lba);
                if (r!=FS_OK) { return r; }
                r=stage(work,d_lba,d_inode);
                if (r!=FS_OK) { return r; }
                r=flush_work(v,work);
                if (r!=FS_OK) { return r; }
            }
            unsigned c_staged=0;
            r=alloc_inode_mut(v,work,&c_staged);
            if (r!=FS_OK) {
                if (r==FS_NO_NODES || r==FS_NO_SPACE) {
                    enum fs_result abort_r=abort_staged_snapshot(v,work);
                    return abort_r==FS_OK ? r : abort_r;
                }
                return r;
            }
            init_staged_inode(cloned,src_inode,
                              ckind==V7_DIRECTORY ? V7_STAGED_DIRECTORY : V7_STAGED_REGULAR,
                              d_id,c_orig,NULL);
            uint64_t c_lba=0;
            r=inode_lba_mut(v,work,c_staged,&c_lba);
            if (r!=FS_OK) { return r; }
            r=stage(work,c_lba,cloned);
            if (r!=FS_OK) { return r; }
        }
        put64(d_inode+INODE_STAGE_DONE,1);
        put64(d_inode+INODE_STAGE_CURSOR,initial_total+1);
        uint64_t d_lba=0;
        r=inode_lba_mut(v,work,d_id,&d_lba);
        if (r!=FS_OK) { return r; }
        r=stage(work,d_lba,d_inode);
        if (r!=FS_OK) { return r; }
        if (work->count>OURFS_V7_MUTATION_EDITS-6) {
            r=flush_work(v,work);
            if (r!=FS_OK) { return r; }
        }
    }
    r=flush_work(v,work);
    if (r!=FS_OK) { return r; }

    unsigned final_total=total_inodes_mut(v,work);
    for (unsigned n=2;n<=final_total;++n) {
        if (n==stage_root_id) { continue; }
        unsigned char inode[OURFS_V7_SECTOR];
        r=inode_at_mut(v,work,n,inode);
        if (r!=FS_OK) { return r; }
        uint64_t kind=get64(inode);
        if (kind!=V7_STAGED_REGULAR && kind!=V7_STAGED_DIRECTORY) { continue; }
        put64(inode,kind==V7_STAGED_DIRECTORY ? V7_DIRECTORY : V7_REGULAR);
        memset(inode+INODE_STAGE_ORIGIN,0,OURFS_V7_SECTOR-INODE_STAGE_ORIGIN);
        uint64_t lba=0;
        r=inode_lba_mut(v,work,n,&lba);
        if (r!=FS_OK) { return r; }
        r=stage(work,lba,inode);
        if (r!=FS_OK) { return r; }
        if (work->count>=OURFS_V7_MUTATION_EDITS-2) {
            r=flush_work(v,work);
            if (r!=FS_OK) { return r; }
        }
    }
    /* Promote and attach staging_root while clearing root staging metadata in one final WAL commit. */
    unsigned char stage_root[OURFS_V7_SECTOR];
    r=inode_at_mut(v,work,stage_root_id,stage_root);
    if (r!=FS_OK) { return r; }
    put64(stage_root,V7_DIRECTORY);
    put64(stage_root+8,parent);
    memset(stage_root+INODE_STAGE_ORIGIN,0,OURFS_V7_SECTOR-INODE_STAGE_ORIGIN);
    r=inode_lba_mut(v,work,stage_root_id,&stage_lba);
    if (r!=FS_OK) { return r; }
    r=stage(work,stage_lba,stage_root);
    if (r!=FS_OK) { return r; }

    r=read_sector_staged(v,work,block_lba(v,v->inodes),root);
    if (r!=FS_OK) { return r; }
    memset(root+ROOT_STAGE_ROOT,0,32);
    r=stage(work,block_lba(v,v->inodes),root);
    if (r!=FS_OK) { return r; }
    return flush_work(v,work);
}

enum fs_result ourfs_v7_snapshot(const struct ourfs_v7_volume *v,struct ourfs_v7_mutation *work,
                                  const char *from,const char *to)
{
    if (v->uid) { return FS_ACCESS; }
    enum fs_result r=mutation_begin(v,work);
    if (r!=FS_OK) { return r; }
    unsigned source,parent,ignored;
    unsigned char inode[OURFS_V7_SECTOR],name[64];
    r=lookup(v,from,&source,inode);
    if (r!=FS_OK) { return r; }
    if (get64(inode)!=V7_DIRECTORY) { return FS_NOT_DIR; }
    r=lookup(v,to,&ignored,inode);
    if (r!=FS_NOT_FOUND) { return r==FS_OK ? FS_EXISTS : r; }
    r=parent_and_name(v,to,&parent,name);
    if (r!=FS_OK) { return r; }

    unsigned total=total_inodes_mut(v,work);
    unsigned original[OURFS_V7_MUTATION_EDITS]={source},copy[OURFS_V7_MUTATION_EDITS];
    unsigned parents[OURFS_V7_MUTATION_EDITS];
    unsigned count=1,free_count=0;
    bool overflow=false;
    for (unsigned id=2;id<=total;++id) {
        r=inode_at(v,id,inode);
        if (r!=FS_OK) { return r; }
        if (!get64(inode) && free_count<OURFS_V7_MUTATION_EDITS) { copy[free_count++]=id; }
    }
    for (unsigned i=0;i<count && !overflow;++i) {
        for (unsigned id=2;id<=total;++id) {
            r=inode_at(v,id,inode);
            if (r!=FS_OK) { return r; }
            uint64_t kind=get64(inode);
            if ((kind!=V7_REGULAR && kind!=V7_DIRECTORY) || get64(inode+8)!=original[i]) { continue; }
            if (count==OURFS_V7_MUTATION_EDITS) { overflow=true;break; }
            original[count]=id;parents[count++]=i;
        }
    }
    if (overflow || free_count<count) {
        return snapshot_staged(v,work,source,parent,name,total);
    }
    for (unsigned i=0;i<count;++i) {
        r=inode_at(v,original[i],inode);
        if (r!=FS_OK) { return r; }
        memset(inode+INODE_STAGE_ORIGIN,0,OURFS_V7_SECTOR-INODE_STAGE_ORIGIN);
        put64(inode+8,i ? copy[parents[i]] : parent);
        if (!i) { memcpy(inode+32,name,sizeof(name)); }
        uint64_t lba=0;
        r=inode_lba_mut(v,work,copy[i],&lba);
        if (r!=FS_OK) { return r; }
        r=stage(work,lba,inode);
        if (r!=FS_OK) { return r; }
    }
    return ourfs_v7_commit(&v->journal,work->edits,work->count);
}

static enum fs_result write_inode_sector(const struct ourfs_v7_volume *v,unsigned id,const unsigned char *bytes)
{
    uint64_t lba=0;
    enum fs_result r=inode_lba_mut(v,NULL,id,&lba);
    if (r!=FS_OK) { return r; }
    return block_write(v->device,lba,bytes)==BLOCK_OK ? FS_OK : FS_IO;
}

static enum fs_result rebuild_repair_bits(const struct ourfs_v7_volume *v,const unsigned char *root,
                                         uint64_t ext_blocks,const unsigned char *parents,
                                         unsigned up_to,unsigned char *bits,unsigned char *leaves,size_t bytes)
{
    memset(bits,0,bytes);
    if (leaves) { memset(leaves,0,bytes); }
    for (uint64_t i=0;i<v->data;++i) { (void)set_bit(bits,i); }
    if (ext_blocks>ROOT_DIRECT_EXT) { (void)set_bit(bits,get64(root+ROOT_EXT_INDIRECT)); }
    for (unsigned slot=0;slot<ext_blocks;++slot) {
        uint64_t blk=0;
        enum fs_result r=ext_slot_block_mut(v,NULL,root,slot,&blk);
        if (r!=FS_OK) { return r; }
        (void)set_bit(bits,blk);
    }
    for (unsigned n=2;n<=up_to;++n) {
        unsigned p=parent_at(parents,n);
        if (!(p&PARENT_ID_MASK) || (p&PARENT_DIR_BIT)) { continue; }
        unsigned char inode[OURFS_V7_SECTOR];
        enum fs_result r=inode_at(v,n,inode);
        if (r!=FS_OK) { return r; }
        uint64_t length=get64(inode+16),extent=get64(inode+24);
        uint64_t file_blocks=length ? (length-1)/V7_BLOCK_BYTES+1 : 0;
        r=file_extents(v,bits,leaves,extent,file_blocks);
        if (r!=FS_OK) { return r; }
    }
    return FS_OK;
}

enum fs_result ourfs_v7_repair(const struct ourfs_v7_volume *v,void *workspace,size_t capacity,
                               struct ourfs_v7_repair_report *report)
{
    if (!v || !v->device || !workspace || !report) { return FS_BAD_ARGUMENT; }
    if (!v->device->write || !v->device->flush) { return FS_READ_ONLY; }
    *report=(struct ourfs_v7_repair_report){0};

    if (v->journal.log_sectors) {
        bool pending=false;
        enum fs_result r=ourfs_v7_check(&v->journal,&pending);
        if (r==FS_IO) { return FS_IO; }
        if (r==FS_CORRUPT) {
            if (block_write(v->device,v->journal.start,empty)!=BLOCK_OK ||
                block_flush(v->device)!=BLOCK_OK) { return FS_IO; }
            ++report->journal_cleared;
        } else if (pending) {
            r=ourfs_v7_replay(&v->journal);
            if (r==FS_CORRUPT) {
                if (block_write(v->device,v->journal.start,empty)!=BLOCK_OK ||
                    block_flush(v->device)!=BLOCK_OK) { return FS_IO; }
                ++report->journal_cleared;
            } else if (r!=FS_OK) { return r; }
            else { ++report->journal_replayed; }
        }
    }

    unsigned char root[OURFS_V7_SECTOR];
    if (read_block(v,v->inodes,root)!=FS_OK) { return FS_IO; }
    bool root_dirty=false;
    if (get64(root)!=V7_DIRECTORY || get64(root+8)!=1 || get64(root+16) || get64(root+24) ||
        root[32] || !owner_fields_valid(v,root) || !same(root+INODE_STAGE_ORIGIN,empty,8)) {
        put64(root,V7_DIRECTORY);put64(root+8,1);put64(root+16,0);put64(root+24,0);
        memset(root+32,0,64);
        memset(root+INODE_STAGE_ORIGIN,0,8);
        if (!owner_fields_valid(v,root)) {
            put64(root+INODE_MODE,0);put64(root+INODE_UID,0);put64(root+INODE_GID,0);
        }
        root_dirty=true;
        ++report->inodes_cleared;
    }

    uint64_t staging_root_id=get64(root+ROOT_STAGE_ROOT);
    if (!same(root+ROOT_STAGE_ROOT,empty,32)) {
        memset(root+ROOT_STAGE_ROOT,0,32);
        root_dirty=true;
    }

    unsigned max_ext=max_ext_blocks(v);
    uint64_t ext_blocks=get64(root+ROOT_EXT_COUNT);
    if (ext_blocks>max_ext) {
        /* Clamp out-of-range headers to base inode count to match ourfs_v7_workspace(). */
        ext_blocks=0;
        put64(root+ROOT_EXT_COUNT,0);
        put64(root+ROOT_EXT_INDIRECT,0);
        memset(root+ROOT_EXT_DIRECT,0,ROOT_DIRECT_EXT*8);
        root_dirty=true;
        ++report->inode_blocks_reclaimed;
    }
    unsigned total=v->inode_count+(unsigned)ext_blocks*OURFS_V7_INODE_EXT_SLOTS;
    size_t bytes=(size_t)((v->blocks-1)/8+1);
    unsigned bitmaps=v->features&OURFS_V7_CHECKED ? 2 : 1;
    if (!total || total>OURFS_V7_INODES || bytes>(SIZE_MAX-total*2u)/bitmaps) { return FS_NO_SPACE; }
    size_t required=bytes*bitmaps+total*2u;
    if (capacity<required) { return FS_NO_SPACE; }

    unsigned char *bits=workspace;
    unsigned char *leaves=v->features&OURFS_V7_CHECKED ? bits+bytes : NULL;
    unsigned char *parents=bits+bytes*(leaves ? 2 : 1);
    memset(bits,0,required);
    for (uint64_t i=0;i<v->data;++i) { (void)set_bit(bits,i); }

    if (ext_blocks<=ROOT_DIRECT_EXT) {
        if (get64(root+ROOT_EXT_INDIRECT)) {
            put64(root+ROOT_EXT_INDIRECT,0);
            root_dirty=true;
        }
    } else {
        uint64_t ind=get64(root+ROOT_EXT_INDIRECT);
        if (ind<v->data || ind>=v->blocks || !set_bit(bits,ind)) {
            ext_blocks=ROOT_DIRECT_EXT;
            put64(root+ROOT_EXT_COUNT,ext_blocks);
            put64(root+ROOT_EXT_INDIRECT,0);
            root_dirty=true;
            ++report->inode_blocks_reclaimed;
        }
    }
    for (unsigned slot=0;slot<ext_blocks;++slot) {
        uint64_t blk=0;
        enum fs_result r=ext_slot_block_mut(v,NULL,root,slot,&blk);
        if (r==FS_IO) { return FS_IO; }
        if (r!=FS_OK || !set_bit(bits,blk)) {
            report->inode_blocks_reclaimed+=(unsigned)(ext_blocks-slot);
            ext_blocks=slot;
            put64(root+ROOT_EXT_COUNT,ext_blocks);
            if (ext_blocks<=ROOT_DIRECT_EXT && get64(root+ROOT_EXT_INDIRECT)) {
                put64(root+ROOT_EXT_INDIRECT,0);
                ++report->inode_blocks_reclaimed;
            }
            root_dirty=true;
            break;
        }
    }
    for (unsigned slot=(unsigned)ext_blocks;slot<ROOT_DIRECT_EXT;++slot) {
        if (get64(root+ROOT_EXT_DIRECT+slot*8)) {
            put64(root+ROOT_EXT_DIRECT+slot*8,0);
            root_dirty=true;
        }
    }
    if (ext_blocks>ROOT_DIRECT_EXT) {
        uint64_t ind=get64(root+ROOT_EXT_INDIRECT);
        for (unsigned sec=0;sec<OURFS_V7_BLOCK_SECTORS;++sec) {
            unsigned char ind_sec[OURFS_V7_SECTOR];
            if (block_read(v->device,block_lba(v,ind)+sec,ind_sec)!=BLOCK_OK) { return FS_IO; }
            bool dirty=false;
            for (unsigned k=0;k<IND_ENTRIES_PER_SEC;++k) {
                uint64_t slot=ROOT_DIRECT_EXT+(uint64_t)sec*IND_ENTRIES_PER_SEC+k;
                if (slot>=ext_blocks && get64(ind_sec+k*8)) {
                    put64(ind_sec+k*8,0);dirty=true;
                }
            }
            if (dirty && block_write(v->device,block_lba(v,ind)+sec,ind_sec)!=BLOCK_OK) { return FS_IO; }
        }
    }
    if (root_dirty && block_write(v->device,block_lba(v,v->inodes),root)!=BLOCK_OK) { return FS_IO; }
    total=v->inode_count+(unsigned)ext_blocks*OURFS_V7_INODE_EXT_SLOTS;

    for (unsigned n=2;n<=total;++n) {
        unsigned char inode[OURFS_V7_SECTOR];
        enum fs_result r=inode_at(v,n,inode);
        if (r!=FS_OK) { return r; }
        uint64_t kind=get64(inode),parent=get64(inode+8),length=get64(inode+16),extent=get64(inode+24);
        if (!kind) {
            if (!same(inode,empty,sizeof(inode))) {
                r=write_inode_sector(v,n,empty);
                if (r!=FS_OK) { return r; }
                ++report->inodes_cleared;
            }
            continue;
        }
        if (kind==V7_STAGED_REGULAR || kind==V7_STAGED_DIRECTORY || (staging_root_id && n==staging_root_id)) {
            r=write_inode_sector(v,n,empty);
            if (r!=FS_OK) { return r; }
            set_parent_entry(parents,n,PARENT_STAGE_BIT);
            ++report->staging_reclaimed;
            continue;
        }
        bool dup=false;
        if ((kind!=V7_REGULAR && kind!=V7_DIRECTORY) || !owner_fields_valid(v,inode) ||
            !parent || parent>total || parent==n || !entry_name(inode+32) ||
            (kind==V7_DIRECTORY && (length || extent))) {
            dup=true;
        } else {
            unsigned char previous[OURFS_V7_SECTOR];
            for (unsigned i=2;i<n;++i) {
                if ((parent_at(parents,i)&PARENT_ID_MASK)!=parent) { continue; }
                r=inode_at(v,i,previous);
                if (r!=FS_OK) { return r; }
                for (unsigned k=0;k<64;++k) {
                    if (inode[32+k]!=previous[32+k]) { break; }
                    if (!inode[32+k]) { dup=true;break; }
                }
                if (dup) { break; }
            }
        }
        if (dup) {
            r=write_inode_sector(v,n,empty);
            if (r!=FS_OK) { return r; }
            ++report->inodes_cleared;
            continue;
        }
        set_parent_entry(parents,n,(unsigned)parent|(kind==V7_DIRECTORY ? PARENT_DIR_BIT : 0));
    }

    for (;;) {
        bool changed=false;
        for (unsigned n=2;n<=total;++n) {
            unsigned p=parent_at(parents,n);
            if (!(p&PARENT_ID_MASK)) { continue; }
            unsigned cur=p&PARENT_ID_MASK;
            bool from_staging=false;
            for (unsigned depth=0;cur!=1;++depth) {
                unsigned pp=parent_at(parents,cur);
                if (pp&PARENT_STAGE_BIT) { from_staging=true;break; }
                if (!(pp&PARENT_ID_MASK) || !(pp&PARENT_DIR_BIT) || depth>=total) { break; }
                cur=pp&PARENT_ID_MASK;
            }
            if (cur!=1) {
                enum fs_result r=write_inode_sector(v,n,empty);
                if (r!=FS_OK) { return r; }
                set_parent_entry(parents,n,from_staging ? PARENT_STAGE_BIT : 0);
                if (from_staging) { ++report->staging_reclaimed; }
                else { ++report->inodes_cleared; }
                changed=true;
            }
        }
        if (!changed) { break; }
    }

    for (unsigned n=2;n<=total;++n) {
        unsigned p=parent_at(parents,n);
        if (!(p&PARENT_ID_MASK) || (p&PARENT_DIR_BIT)) { continue; }
        unsigned char inode[OURFS_V7_SECTOR];
        enum fs_result r=inode_at(v,n,inode);
        if (r!=FS_OK) { return r; }
        uint64_t length=get64(inode+16),extent=get64(inode+24);
        uint64_t file_blocks=length ? (length-1)/V7_BLOCK_BYTES+1 : 0;
        r=file_extents(v,bits,leaves,extent,file_blocks);
        if (r==FS_IO) { return FS_IO; }
        if (r!=FS_OK) {
            r=write_inode_sector(v,n,empty);
            if (r!=FS_OK) { return r; }
            set_parent_entry(parents,n,0);
            ++report->extent_errors_cleared;
            r=rebuild_repair_bits(v,root,ext_blocks,parents,n-1,bits,leaves,bytes);
            if (r!=FS_OK) { return r; }
        }
    }

    root_dirty=false;
    while (ext_blocks) {
        unsigned slot=(unsigned)ext_blocks-1;
        unsigned base_id=v->inode_count+slot*OURFS_V7_INODE_EXT_SLOTS+1;
        bool busy=false;
        for (unsigned s=0;s<OURFS_V7_INODE_EXT_SLOTS;++s) {
            if (parent_at(parents,base_id+s)&PARENT_ID_MASK) { busy=true;break; }
        }
        if (busy) { break; }
        --ext_blocks;
        put64(root+ROOT_EXT_COUNT,ext_blocks);
        if (slot<ROOT_DIRECT_EXT) {
            put64(root+ROOT_EXT_DIRECT+slot*8,0);
        } else if (slot==ROOT_DIRECT_EXT) {
            put64(root+ROOT_EXT_INDIRECT,0);
            ++report->inode_blocks_reclaimed;
        } else {
            uint64_t ind=get64(root+ROOT_EXT_INDIRECT);
            uint64_t idx=slot-ROOT_DIRECT_EXT;
            uint64_t ind_lba=block_lba(v,ind)+idx/IND_ENTRIES_PER_SEC;
            unsigned char ind_sec[OURFS_V7_SECTOR];
            if (block_read(v->device,ind_lba,ind_sec)!=BLOCK_OK) { return FS_IO; }
            put64(ind_sec+(idx%IND_ENTRIES_PER_SEC)*8,0);
            if (block_write(v->device,ind_lba,ind_sec)!=BLOCK_OK) { return FS_IO; }
        }
        root_dirty=true;
        ++report->inode_blocks_reclaimed;
    }
    if (root_dirty && block_write(v->device,block_lba(v,v->inodes),root)!=BLOCK_OK) { return FS_IO; }
    total=v->inode_count+(unsigned)ext_blocks*OURFS_V7_INODE_EXT_SLOTS;

    /* Recompute allocation bitmap cleanly from surviving metadata and regular extent trees. */
    enum fs_result br=rebuild_repair_bits(v,root,ext_blocks,parents,total,bits,leaves,bytes);
    if (br!=FS_OK) { return br; }

    for (uint64_t i=0;i<(uint64_t)v->bitmap_blocks*OURFS_V7_BLOCK_SECTORS;++i) {
        unsigned char sector[OURFS_V7_SECTOR],want[OURFS_V7_SECTOR]={0};
        uint64_t lba=v->first+v->bitmap*OURFS_V7_BLOCK_SECTORS+i;
        if (block_read(v->device,lba,sector)!=BLOCK_OK) { return FS_IO; }
        uint64_t offset=i*OURFS_V7_SECTOR;
        size_t remaining=offset<bytes ? bytes-(size_t)offset : 0;
        if (remaining>sizeof(want)) { remaining=sizeof(want); }
        if (remaining) { memcpy(want,bits+offset,remaining); }
        if (!same(sector,want,sizeof(sector))) {
            if (block_write(v->device,lba,want)!=BLOCK_OK) { return FS_IO; }
            ++report->bitmap_fixed;
        }
    }
    if (block_flush(v->device)!=BLOCK_OK) { return FS_IO; }
    return ourfs_v7_validate(v,workspace,capacity);
}

enum fs_result ourfs_v7_format(const struct block_device *device,uint64_t first,uint64_t sectors,
                               unsigned inode_count,unsigned features)
{
    if (!device || !device->capacity_known || !device->write || !device->flush ||
        first>=device->sectors || sectors>device->sectors-first) { return FS_BAD_ARGUMENT; }
    if (features!=0 && features!=OURFS_V7_CHECKED &&
        features!=(OURFS_V7_CHECKED|OURFS_V7_OWNERS)) { return FS_UNSUPPORTED; }
    uint64_t blocks=sectors/OURFS_V7_BLOCK_SECTORS;
    if (!inode_count || inode_count>OURFS_V7_INODES || blocks<16) { return FS_NO_SPACE; }
    uint64_t bits_per_block=OURFS_V7_BLOCK_SECTORS*OURFS_V7_SECTOR*8;
    uint64_t bitmap_blocks=(blocks-1)/bits_per_block+1;
    uint64_t inodes_blk=5,bitmap_blk=inodes_blk+inode_count,data_blk=bitmap_blk+bitmap_blocks;
    if (data_blk+4>blocks) { return FS_NO_SPACE; }
    unsigned journal_sectors=features ? 25u : 0;
    uint64_t journal_start=journal_sectors ? OURFS_V7_BLOCK_SECTORS : 0;
    unsigned char sector[OURFS_V7_SECTOR];
    /* Clear journal and inode table sectors unconditionally. */
    for (uint64_t s=OURFS_V7_BLOCK_SECTORS;s<bitmap_blk*OURFS_V7_BLOCK_SECTORS;++s) {
        if (block_write(device,first+s,empty)!=BLOCK_OK) { return FS_IO; }
    }
    memset(sector,0,sizeof(sector));
    put64(sector,V7_DIRECTORY);put64(sector+8,1);
    if (features&OURFS_V7_OWNERS) { put64(sector+INODE_MODE,MODE_PRESENT|0777); }
    if (block_write(device,first+inodes_blk*OURFS_V7_BLOCK_SECTORS,sector)!=BLOCK_OK) { return FS_IO; }
    for (uint64_t b=0;b<bitmap_blocks*OURFS_V7_BLOCK_SECTORS;++b) {
        memset(sector,0,sizeof(sector));
        uint64_t bit_base=b*OURFS_V7_SECTOR*8;
        if (bit_base<data_blk) {
            uint64_t limit=data_blk-bit_base;
            if (limit>OURFS_V7_SECTOR*8) { limit=OURFS_V7_SECTOR*8; }
            for (uint64_t bit=0;bit<limit;++bit) { sector[bit/8]|=(unsigned char)(1u<<(bit%8)); }
        }
        if (block_write(device,first+bitmap_blk*OURFS_V7_BLOCK_SECTORS+b,sector)!=BLOCK_OK) { return FS_IO; }
    }
    memset(sector,0,sizeof(sector));
    memcpy(sector,"OUROSFV7",8);
    put64(sector+8,blocks);put64(sector+16,inodes_blk);put64(sector+24,bitmap_blk);
    put64(sector+32,data_blk);put64(sector+40,inode_count);
    put64(sector+48,journal_start);put64(sector+56,journal_sectors);put64(sector+64,features);
    if (block_write(device,first,sector)!=BLOCK_OK || block_flush(device)!=BLOCK_OK) { return FS_IO; }
    struct ourfs_v7_volume check;
    return ourfs_v7_volume_open(&check,device,first);
}
