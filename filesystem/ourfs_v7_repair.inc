static enum fs_result write_inode_sector(const struct ourfs_v7_volume *v,unsigned id,const unsigned char *bytes)
{
    uint64_t lba=0;
    enum fs_result r=inode_lba_mut(v,NULL,id,&lba);
    if (r!=FS_OK) { return r; }
    return block_write(v->device,lba,bytes)==BLOCK_OK ? FS_OK : FS_IO;
}

static enum fs_result rebuild_repair_bits(const struct ourfs_v7_volume *v,const unsigned char *root,
                                         uint64_t ext_blocks,const unsigned char *parents,
                                         unsigned up_to,struct extent_marks marks,size_t mark_bytes)
{
    unsigned char *bits=marks.bits;
    memset(bits,0,mark_bytes);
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
        r=file_extents(v,marks,extent,file_blocks,get64(inode+INODE_RADIX));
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

    if (v->features&OURFS_V7_LARGE_INDEX) { return ourfs_v7_validate(v,workspace,capacity); }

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
    size_t mark_bytes=mark_capacity(v);
    if (!total || total>OURFS_V7_INODES || !mark_bytes || mark_bytes>SIZE_MAX-total*PARENT_BYTES) { return FS_NO_SPACE; }
    size_t required=mark_bytes+total*PARENT_BYTES;
    if (capacity<required) { return FS_NO_SPACE; }

    unsigned char *bits=workspace;
    struct extent_marks marks=extent_marks(v,bits);
    unsigned char *parents=bits+mark_bytes;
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
        r=file_extents(v,marks,extent,file_blocks,get64(inode+INODE_RADIX));
        if (r==FS_IO) { return FS_IO; }
        if (r!=FS_OK) {
            r=write_inode_sector(v,n,empty);
            if (r!=FS_OK) { return r; }
            set_parent_entry(parents,n,0);
            ++report->extent_errors_cleared;
            r=rebuild_repair_bits(v,root,ext_blocks,parents,n-1,marks,mark_bytes);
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
    enum fs_result br=rebuild_repair_bits(v,root,ext_blocks,parents,total,marks,mark_bytes);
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
