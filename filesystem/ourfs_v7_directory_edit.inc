static enum fs_result index_change(const struct ourfs_v7_volume *v,struct ourfs_v7_mutation *work,
                                  unsigned id,unsigned char *inode,bool insert)
{
    if (!(v->features&OURFS_V7_LARGE_INDEX)) { return FS_OK; }
    uint64_t root_lba=block_lba(v,v->inodes);
    unsigned char row[OURFS_V7_SECTOR];
    enum fs_result r=read_sector_staged(v,work,root_lba,row);
    if (r!=FS_OK) { return r; }
    uint64_t index=get64(row+ROOT_DIR_INDEX);
    if (!index && insert) {
        r=allocate_block(v,work,&index);
        if (r!=FS_OK) { return r; }
        for (unsigned i=0;i<OURFS_V7_BLOCK_SECTORS;++i) {
            if (block_write(v->device,block_lba(v,index)+i,empty)!=BLOCK_OK) { return FS_IO; }
        }
        put64(row+ROOT_DIR_INDEX,index);
        r=stage(work,root_lba,row);
        if (r!=FS_OK) { return r; }
    }
    if (index<v->data || index>=v->blocks) { return FS_CORRUPT; }
    unsigned bucket=name_bucket((unsigned)get64(inode+8),inode+32,name_length(inode+32));
    uint64_t lba=block_lba(v,index)+bucket/NAME_BUCKETS_PER_SECTOR;
    unsigned offset=2*(bucket%NAME_BUCKETS_PER_SECTOR);
    r=read_sector_staged(v,work,lba,row);
    if (r!=FS_OK) { return r; }
    unsigned next=index_id(row+offset);
    if (insert) {
        put64(inode+INODE_NAME_NEXT,next);put_index_id(row+offset,id);
        return stage(work,lba,row);
    }
    bool head=true;
    for (unsigned hops=0;next && hops<LARGE_INODES;++hops) {
        if (next==id) {
            uint64_t successor=get64(inode+INODE_NAME_NEXT);
            if (successor>LARGE_INODES) { return FS_CORRUPT; }
            if (head) { put_index_id(row+offset,(unsigned)successor); }
            else { put64(row+INODE_NAME_NEXT,successor); }
            return stage(work,lba,row);
        }
        r=inode_lba_mut(v,work,next,&lba);
        if (r!=FS_OK) { return r; }
        r=read_sector_staged(v,work,lba,row);
        if (r!=FS_OK) { return r; }
        uint64_t link=get64(row+INODE_NAME_NEXT);
        if (link>LARGE_INODES) { return FS_CORRUPT; }
        next=(unsigned)link;head=false;
    }
    return FS_CORRUPT;
}

struct extent_ref {
    uint64_t block,first;
    unsigned char digest[32];
};
