static unsigned name_length(const unsigned char *name)
{
    unsigned n=0;
    while (n<64 && name[n]) { ++n; }
    return n;
}

static unsigned name_bucket(unsigned parent,const unsigned char *name,size_t len)
{
    uint32_t hash=(2166136261u^parent)*16777619u;
    for (size_t i=0;i<len;++i) { hash=(hash^name[i])*16777619u; }
    return (hash^(hash>>16))&(NAME_BUCKETS-1);
}

static unsigned index_id(const unsigned char *p)
{ return (unsigned)p[0]|(unsigned)p[1]<<8; }

static void put_index_id(unsigned char *p,unsigned id)
{ p[0]=(unsigned char)id;p[1]=(unsigned char)(id>>8); }

static enum fs_result indexed_child(const struct ourfs_v7_volume *v,unsigned parent,
                                     const unsigned char *name,unsigned len,unsigned *id,unsigned char *inode)
{
    unsigned char sector[OURFS_V7_SECTOR];
    if (read_block(v,v->inodes,sector)!=FS_OK) { return FS_IO; }
    uint64_t index=get64(sector+ROOT_DIR_INDEX);
    if (!index) { return FS_NOT_FOUND; }
    if (index<v->data || index>=v->blocks) { return FS_CORRUPT; }
    unsigned bucket=name_bucket(parent,name,len);
    if (block_read(v->device,block_lba(v,index)+bucket/NAME_BUCKETS_PER_SECTOR,sector)!=BLOCK_OK) { return FS_IO; }
    unsigned child=index_id(sector+2*(bucket%NAME_BUCKETS_PER_SECTOR));
    for (unsigned hops=0;child;++hops) {
        if (child<2 || child>LARGE_INODES || hops>=LARGE_INODES) { return FS_CORRUPT; }
        enum fs_result r=inode_at(v,child,inode);
        if (r!=FS_OK) { return r; }
        uint64_t kind=get64(inode),next=get64(inode+INODE_NAME_NEXT);
        if ((kind!=V7_DIRECTORY && kind!=V7_REGULAR) || next>LARGE_INODES || !entry_name(inode+32)) { return FS_CORRUPT; }
        if (get64(inode+8)==parent && !inode[32+len] && same(inode+32,name,len)) { *id=child;return FS_OK; }
        child=(unsigned)next;
    }
    return FS_NOT_FOUND;
}

static enum fs_result validate_names(const struct ourfs_v7_volume *v,uint64_t index,
                                     const unsigned char *parents,unsigned total,unsigned entries)
{
    if (!index) { return entries ? FS_CORRUPT : FS_OK; }
    unsigned seen=0;
    for (unsigned s=0;s<OURFS_V7_BLOCK_SECTORS;++s) {
        unsigned char buckets[OURFS_V7_SECTOR];
        if (block_read(v->device,block_lba(v,index)+s,buckets)!=BLOCK_OK) { return FS_IO; }
        for (unsigned i=0;i<NAME_BUCKETS_PER_SECTOR;++i) {
            unsigned id=index_id(buckets+i*2);
            while (id) {
                if (id<2 || id>total || !parent_at(parents,id) || ++seen>entries) { return FS_CORRUPT; }
                unsigned char inode[OURFS_V7_SECTOR];
                enum fs_result r=inode_at(v,id,inode);
                if (r!=FS_OK) { return r; }
                unsigned parent=(unsigned)get64(inode+8);
                if (name_bucket(parent,inode+32,name_length(inode+32))!=s*NAME_BUCKETS_PER_SECTOR+i ||
                    get64(inode+INODE_NAME_NEXT)>total) { return FS_CORRUPT; }
                id=(unsigned)get64(inode+INODE_NAME_NEXT);
            }
        }
    }
    return seen==entries ? FS_OK : FS_CORRUPT;
}
