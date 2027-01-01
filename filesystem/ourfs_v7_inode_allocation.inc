static enum fs_result allocate_range(const struct ourfs_v7_volume *v,struct ourfs_v7_mutation *work,
                                     uint64_t start,uint64_t end,unsigned count,uint64_t *result)
{
    const uint64_t bits=OURFS_V7_SECTOR*8;
    for (uint64_t base=start/bits*bits;base<end;base+=bits) {
        uint64_t lba=block_lba(v,v->bitmap)+base/bits;
        unsigned char sector[OURFS_V7_SECTOR];
        enum fs_result r=read_sector_staged(v,work,lba,sector);
        if (r!=FS_OK) { return r; }
        unsigned char committed[OURFS_V7_SECTOR];
        /* Staged clears cannot feed allocations until publication. The old
         * root must remain readable if the transaction is interrupted. */
        if (work->released && block_read(v->device,lba,committed)!=BLOCK_OK) { return FS_IO; }
        uint64_t first=base<start ? start-base : 0;
        unsigned run=0;
        for (uint64_t i=first;i<bits && i<end-base;++i) {
            unsigned char mask=(unsigned char)(1u<<(i%8));
            if ((sector[i/8]&mask) || (work->released && (committed[i/8]&mask))) {
                run=0;
                continue;
            }
            if (++run!=count) { continue; }
            uint64_t begin=i+1-count;
            for (uint64_t b=begin;b<=i;++b) { sector[b/8]|=(unsigned char)(1u<<(b%8)); }
            enum fs_result result_code=stage(work,lba,sector);
            if (result_code!=FS_OK) { return result_code; }
            *result=base+begin;
            work->allocation_next=base+i+1;
            return FS_OK;
        }
    }
    return FS_NO_SPACE;
}

/* Wide writes use a locality hint. Always fall back to the lower free range. */
static enum fs_result allocate_run(const struct ourfs_v7_volume *v,struct ourfs_v7_mutation *work,
                                   unsigned count,uint64_t *result)
{
    uint64_t start=work->allocation_next;
    enum fs_result r=allocate_range(v,work,start,v->blocks,count,result);
    if (r==FS_NO_SPACE && start>v->data && (v->features&OURFS_V7_WIDE_FILES)) {
        r=allocate_range(v,work,v->data,start,count,result);
    }
    return r;
}

static enum fs_result allocate_block(const struct ourfs_v7_volume *v,struct ourfs_v7_mutation *work,uint64_t *result)
{ return allocate_run(v,work,1,result); }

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
    work->released=true;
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
    } else {
        unsigned idx=(unsigned)ext-ROOT_DIRECT_EXT;
        unsigned field=indirect_field(idx/IND_ENTRIES_MAX);
        idx%=IND_ENTRIES_MAX;
        uint64_t ind=get64(root+field);
        unsigned char row[OURFS_V7_SECTOR]={0};
        if (!idx) {
            r=allocate_block(v,work,&ind);
            if (r!=FS_OK) { return r; }
            for (unsigned s=1;s<OURFS_V7_BLOCK_SECTORS;++s) {
                if (block_write(v->device,block_lba(v,ind)+s,empty)!=BLOCK_OK) { return FS_IO; }
            }
            put64(root+field,ind);
        } else {
            if (ind<v->data || ind>=v->blocks) { return FS_CORRUPT; }
            r=read_sector_staged(v,work,block_lba(v,ind)+idx/IND_ENTRIES_PER_SEC,row);
            if (r!=FS_OK) { return r; }
        }
        put64(row+(idx%IND_ENTRIES_PER_SEC)*8,ext_blk);
        r=stage(work,block_lba(v,ind)+idx/IND_ENTRIES_PER_SEC,row);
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
        unsigned idx=slot>=ROOT_DIRECT_EXT ? (unsigned)slot-ROOT_DIRECT_EXT : 0;
        unsigned field=indirect_field(idx/IND_ENTRIES_MAX);
        idx%=IND_ENTRIES_MAX;
        uint64_t ind=get64(root+field),ind_lba=0;
        if (slot>=ROOT_DIRECT_EXT) {
            ind_lba=idx ? block_lba(v,ind)+idx/IND_ENTRIES_PER_SEC :
                         block_lba(v,v->bitmap)+(ind/8)/OURFS_V7_SECTOR;
            if (ind_lba!=bmap_lba && !staged(work,ind_lba)) { ++needed; }
        }
        if (work->count+needed>OURFS_V7_MUTATION_EDITS) { return FS_OK; }
        r=free_block(v,work,ext_blk);
        if (r!=FS_OK) { return r; }
        if (slot<ROOT_DIRECT_EXT) {
            put64(root+ROOT_EXT_DIRECT+slot*8,0);
        } else if (!idx) {
            r=free_block(v,work,ind);
            if (r!=FS_OK) { return r; }
            put64(root+field,0);
        } else {
            unsigned char row[OURFS_V7_SECTOR];
            r=read_sector_staged(v,work,ind_lba,row);
            if (r!=FS_OK) { return r; }
            put64(row+(idx%IND_ENTRIES_PER_SEC)*8,0);
            r=stage(work,ind_lba,row);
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
    bool large=(v->features&OURFS_V7_LARGE_INDEX)!=0;
    unsigned char sector[OURFS_V7_SECTOR],root[OURFS_V7_SECTOR];
    uint64_t root_lba=block_lba(v,v->inodes),hint=2;
    if (large) {
        enum fs_result r=read_sector_staged(v,work,root_lba,root);
        if (r!=FS_OK) { return r; }
        hint=get64(root+ROOT_FREE_HINT);
        if (hint<2 || hint>total+1) { hint=2; }
    }
    enum fs_result result=FS_NO_NODES;
    for (unsigned number=(unsigned)hint;number<=total;++number) {
        enum fs_result r=inode_at_mut(v,work,number,sector);
        if (r!=FS_OK) { return r; }
        if (same(sector,empty,sizeof(sector))) { *id_out=number;result=FS_OK;break; }
    }
    if (result!=FS_OK) {
        result=expand_inode_table(v,work,id_out);
        if (result==FS_NO_NODES) {
            for (unsigned number=2;number<hint;++number) {
                enum fs_result r=inode_at_mut(v,work,number,sector);
                if (r!=FS_OK) { return r; }
                if (same(sector,empty,sizeof(sector))) { *id_out=number;result=FS_OK;break; }
            }
        }
    }
    if (!large || result!=FS_OK) { return result; }
    result=read_sector_staged(v,work,root_lba,root);
    if (result!=FS_OK) { return result; }
    put64(root+ROOT_FREE_HINT,*id_out+1);
    return stage(work,root_lba,root);
}
