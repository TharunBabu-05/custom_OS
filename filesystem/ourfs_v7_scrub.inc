enum fs_result ourfs_v7_scrub_step(const struct ourfs_v7_volume *v,struct ourfs_v7_scrub *cursor,void *block)
{
    if (!v || !cursor || !block) { return FS_BAD_ARGUMENT; }
    if (!(v->features&OURFS_V7_CHECKED)) { return FS_UNSUPPORTED; }
    if (cursor->done) { return FS_OK; }
    if (!cursor->inode) { cursor->inode=1; }
    unsigned limit=total_inodes_mut(v,NULL);
    if (!limit) { return FS_CORRUPT; }
    if (cursor->inode>limit) { cursor->done=true;return FS_OK; }
    unsigned char inode[OURFS_V7_SECTOR];
    enum fs_result r=inode_at(v,cursor->inode,inode);
    if (r!=FS_OK) { return r; }
    memcpy(cursor->name,inode+32,sizeof(cursor->name)-1);
    cursor->name[sizeof(cursor->name)-1]=0;
    cursor->failed_block=0;
    uint64_t kind=get64(inode),parent=get64(inode+8),length=get64(inode+16),extent=get64(inode+24);
    if (cursor->inode==1 && (kind!=V7_DIRECTORY || parent!=1 || inode[32])) { return FS_CORRUPT; }
    if (kind && !owner_fields_valid(v,inode)) { return FS_CORRUPT; }
    if (kind==V7_REGULAR || kind==V7_DIRECTORY) {
        if (cursor->inode>1 && (!parent || parent>limit || parent==cursor->inode || !entry_name(inode+32))) {
            return FS_CORRUPT;
        }
    } else if (kind!=V7_STAGED_REGULAR && kind!=V7_STAGED_DIRECTORY &&
               (kind || !same(inode,empty,sizeof(inode)))) { return FS_CORRUPT; }
    if ((kind==V7_DIRECTORY || kind==V7_STAGED_DIRECTORY) && (length || extent)) { return FS_CORRUPT; }
    /* A replacement may change the extent root between slices. */
    if (extent!=cursor->extent) { cursor->offset=0;cursor->extent=extent; }
    if ((kind==V7_REGULAR || kind==V7_STAGED_REGULAR) && extent && cursor->offset<length) {
        size_t count=0;
        cursor->failed_block=0;
        r=read_file_inode(v,inode,cursor->offset,block,V7_BLOCK_BYTES,&count,NULL,&cursor->failed_block);
        if (r!=FS_OK) { return r; }
        cursor->offset+=count;
        if (cursor->offset<length) { return FS_OK; }
    }
    ++cursor->inode;cursor->extent=0;cursor->offset=0;
    cursor->done=cursor->inode>limit;
    return FS_OK;
}
