static unsigned max_ext_blocks(const struct ourfs_v7_volume *v)
{
    if (!v || !v->inode_count || v->inode_count>OURFS_V7_INODES) { return 0; }
    bool large=(v->features&OURFS_V7_LARGE_INDEX)!=0;
    unsigned avail=((large ? LARGE_INODES : OURFS_V7_INODES)-v->inode_count)/OURFS_V7_INODE_EXT_SLOTS;
    unsigned limit=ROOT_DIRECT_EXT+IND_ENTRIES_MAX*(large ? IND_GROUPS : 1);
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

uint64_t ourfs_v7_write_limit(const struct ourfs_v7_volume *v)
{
    if (v && (v->features&OURFS_V7_WIDE_FILES)) { return OURFS_V7_WIDE_WRITE_MAX; }
    return v && (v->features&OURFS_V7_LARGE_INDEX) ? OURFS_V7_WRITE_MAX : 16u*1024*1024;
}

static unsigned indirect_field(unsigned group)
{
    if (group==0) { return ROOT_EXT_INDIRECT; }
    if (group==3) { return ROOT_EXT_FOURTH; }
    return ROOT_EXT_EXTRA+(group-1)*8;
}

static enum fs_result ext_slot_block_mut(const struct ourfs_v7_volume *v,struct ourfs_v7_mutation *work,
                                         const unsigned char *root,uint64_t slot,uint64_t *blk_out)
{
    uint64_t blk=0;
    if (slot<ROOT_DIRECT_EXT) {
        blk=get64(root+ROOT_EXT_DIRECT+slot*8);
    } else {
        uint64_t idx=slot-ROOT_DIRECT_EXT;
        uint64_t ind=get64(root+indirect_field((unsigned)(idx/IND_ENTRIES_MAX)));
        if (ind<v->data || ind>=v->blocks) { return FS_CORRUPT; }
        idx%=IND_ENTRIES_MAX;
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
