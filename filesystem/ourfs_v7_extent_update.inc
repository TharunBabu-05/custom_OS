struct extent_update {
    const struct ourfs_v7_volume *volume;
    struct ourfs_v7_mutation *work;
    const unsigned char *backing_inode; /* Legacy or whole-root-only source. */
    const unsigned char *payload;
    uint64_t size,old_size,offset,end;
    unsigned owner;
    bool compress;
};

static bool zero_block(const unsigned char *data)
{
    for (size_t i=0;i<V7_BLOCK_BYTES;++i) {
        if (data[i]) { return false; }
    }
    return true;
}

static enum fs_result edit_leaf(const struct extent_update *edit,const unsigned char *old,
                                uint64_t first,unsigned char *leaf,unsigned *count)
{
    const struct ourfs_v7_volume *v=edit->volume;
    struct ourfs_v7_mutation *work=edit->work;
    unsigned entries=old ? (unsigned)get64(old+8) : 0, index=0;
    uint64_t batch=0, leaf_base=first*V7_BLOCK_BYTES, leaf_end=leaf_base+OURFS_V7_LEAF_ROWS*V7_BLOCK_BYTES;
    /* A fresh leaf that the write fills with nonzero blocks reserves its
     * data blocks as one contiguous run. Every reserved block is then
     * stored below, so the run never leaves an unreferenced bitmap bit. */
    if ((v->features&OURFS_V7_WIDE_FILES) && !old && !edit->backing_inode && !edit->compress &&
        edit->offset<=leaf_base && edit->end>=leaf_end && edit->size>=leaf_end) {
        const unsigned char *input=edit->payload+(leaf_base-edit->offset);
        bool dense=true;
        for (unsigned i=0;i<OURFS_V7_LEAF_ROWS;++i) {
            if (zero_block(input+i*V7_BLOCK_BYTES)) { dense=false;break; }
        }
        if (dense) {
            enum fs_result r=allocate_run(v,work,OURFS_V7_LEAF_ROWS,&batch);
            if (r!=FS_OK && r!=FS_NO_SPACE) { return r; }
        }
    }
    for (unsigned i=0;i<OURFS_V7_LEAF_ROWS;++i) {
        uint64_t logical=first+i,at=logical*V7_BLOCK_BYTES;
        uint64_t end=at+V7_BLOCK_BYTES;
        const unsigned char *before=NULL;
        if (index<entries && get64(old+16+index*V7_CHECKED_ROW)==logical) {
            before=old+16+index++*V7_CHECKED_ROW;
        }
        unsigned char *row=leaf+16+*count*V7_CHECKED_ROW;
        uint64_t low=at>edit->offset ? at : edit->offset;
        uint64_t high=end<edit->end ? end : edit->end;
        if (at<edit->size && before && high<=low &&
            !(edit->size<edit->old_size && end>edit->size)) {
            memcpy(row,before,V7_CHECKED_ROW);
            ++*count;
            continue;
        }
        if (at<edit->size && (before || high>low || (edit->backing_inode && at<edit->old_size))) {
            enum fs_result r=FS_OK;
            if (before) {
                r=checked_block(v,get64(before+8),before+24,work->block);
            } else {
                memset(work->block,0,sizeof(work->block));
                if (edit->backing_inode && at<edit->old_size) {
                    size_t actual;
                    r=read_file_inode(v,edit->backing_inode,at,work->block,sizeof(work->block),&actual,NULL,NULL);
                }
            }
            if (r!=FS_OK) { return r; }
            if (high>low) {
                memcpy(work->block+(low-at),edit->payload+(low-edit->offset),(size_t)(high-low));
            }
            if (end>edit->size) { memset(work->block+(edit->size-at),0,(size_t)(end-edit->size)); }
            if (!zero_block(work->block)) {
                struct sha256 hash;
                sha256_init(&hash);sha256_update(&hash,work->block,sizeof(work->block));sha256_final(&hash,row+24);
                if (before && same(before+24,row+24,32)) {
                    memcpy(row,before,V7_CHECKED_ROW);
                    ++*count;
                    continue;
                }
                uint64_t block=batch+i;
                if (!batch) {
                    r=allocate_block(v,work,&block);
                    if (r!=FS_OK) { return r; }
                }
                unsigned sectors=OURFS_V7_BLOCK_SECTORS;
                unsigned char packed[V7_BLOCK_BYTES];
                const unsigned char *stored=work->block;
                size_t bytes;
                if (edit->compress && lz4_pack(work->block,sizeof(work->block),packed+16,
                        V7_BLOCK_BYTES-OURFS_V7_SECTOR-16,&bytes)) {
                    memcpy(packed,compressed_magic,8);put64(packed+8,bytes);
                    sectors=(unsigned)((bytes+16+OURFS_V7_SECTOR-1)/OURFS_V7_SECTOR);
                    memset(packed+16+bytes,0,sectors*OURFS_V7_SECTOR-16-bytes);
                    stored=packed;
                }
                for (unsigned s=0;s<sectors;++s) {
                    if (block_write(v->device,block_lba(v,block)+s,stored+s*OURFS_V7_SECTOR)!=BLOCK_OK) {
                        return FS_IO;
                    }
                }
                put64(row,logical);put64(row+8,block);put64(row+16,1);
                ++*count;
            }
        }
        if (before) {
            enum fs_result r=retire_extent(v,work,edit->owner,get64(before+8),logical,V7_DATA_TAG);
            if (r!=FS_OK) { return r; }
        }
    }
    if (index!=entries) { return FS_CORRUPT; }
    put64(leaf+8,*count);
    return FS_OK;
}

static enum fs_result edit_tree(const struct extent_update *edit,uint64_t first,unsigned level,
                                struct extent_ref before,unsigned before_level,struct extent_ref *next)
{
    const struct ourfs_v7_volume *v=edit->volume;
    struct ourfs_v7_mutation *work=edit->work;
    uint64_t at=first*V7_BLOCK_BYTES,end=at+subtree_span(level)*V7_BLOCK_BYTES;
    bool patch=edit->end>edit->offset && edit->offset<end && edit->end>at;
    bool trim=edit->size<edit->old_size && at<edit->old_size && end>edit->size;
    *next=(struct extent_ref){0};
    if (!before.block && (!patch && (!edit->backing_inode || at>=edit->old_size || at>=edit->size))) { return FS_OK; }
    bool existing=before.block && level==before_level;
    if (existing && !patch && !trim) { *next=before;return FS_OK; }

    unsigned char original[OURFS_V7_SECTOR],sector[OURFS_V7_SECTOR]={0};
    if (existing) {
        enum fs_result r=read_extent(v,&before,original);
        if (r!=FS_OK) { return r; }
    }
    unsigned count=0;
    enum fs_result r;
    if (!level) {
        if (existing && (get64(original) || get64(original+8)>OURFS_V7_LEAF_ROWS)) { return FS_CORRUPT; }
        r=edit_leaf(edit,existing ? original : NULL,first,sector,&count);
        if (r!=FS_OK) { return r; }
    } else {
        memcpy(sector,idx_magic,sizeof(idx_magic));
        put64(sector+8,level);
        unsigned index=0,children=0;
        if (existing) {
            unsigned parsed;
            uint64_t old_blocks=edit->old_size ? (edit->old_size-1)/V7_BLOCK_BYTES+1 : 0;
            r=parse_index_header(v,original,before.first,old_blocks,true,level,true,&parsed,&children);
            if (r!=FS_OK) { return r; }
        }
        uint64_t span=subtree_span(level-1);
        for (unsigned i=0;i<OURFS_V7_INDEX_ROWS;++i) {
            uint64_t base=first+i*span;
            struct extent_ref prior={0},child;
            if (index<children) {
                const unsigned char *row=original+V7_INDEX_HDR+index*V7_INDEX_ROW;
                if (get64(row)<base+span) { prior=index_child(row);++index; }
            }
            if (!i && !existing) { prior=before; }
            r=edit_tree(edit,base,level-1,prior,existing ? level-1 : before_level,&child);
            if (r!=FS_OK) { return r; }
            if (!child.block) { continue; }
            unsigned char *row=sector+V7_INDEX_HDR+count++*V7_INDEX_ROW;
            put64(row,child.first);put64(row+8,child.block);memcpy(row+16,child.digest,sizeof(child.digest));
        }
        if (index!=children) { return FS_CORRUPT; }
        put64(sector+16,count);
    }
    if (existing && count && same(sector,original,sizeof(sector))) { *next=before;return FS_OK; }
    if (existing) {
        r=retire_extent(v,work,edit->owner,before.block,before.first,level+1);
        if (r!=FS_OK) { return r; }
    }
    if (!count) { return FS_OK; }
    r=allocate_block(v,work,&next->block);
    if (r!=FS_OK) { return r; }
    if (block_write(v->device,block_lba(v,next->block),sector)!=BLOCK_OK) { return FS_IO; }
    next->first=extent_first(sector,level);
    hash_sector(sector,next->digest);
    return FS_OK;
}

static enum fs_result replace_inode_data(const struct ourfs_v7_volume *v,struct ourfs_v7_mutation *work,
                                         unsigned id,unsigned char *inode,uint64_t size,
                                         uint64_t offset,const void *payload,size_t bytes,bool preserve)
{
    uint64_t root=get64(inode+24),old_size=get64(inode+16);
    enum fs_result r;
    bool reuse=preserve && root && get64(inode+INODE_RADIX)==1;
    if (reuse && !(v->features&OURFS_V7_PATH_COW)) {
        bool shared;
        r=extent_referenced(v,work,id,root,0,0,&shared);
        if (r!=FS_OK) { return r; }
        reuse=!shared;
    }
    struct extent_ref before={0},next={0};
    unsigned before_level=0,level=0;
    if (reuse) {
        unsigned char sector[OURFS_V7_SECTOR];
        if (root<v->data || root>=v->blocks) { return FS_CORRUPT; }
        if (read_block(v,root,sector)!=FS_OK) { return FS_IO; }
        if (same(sector,idx_magic,sizeof(idx_magic))) {
            uint64_t height=get64(sector+8);
            if (!height || height>tree_max_level(v)) { return FS_CORRUPT; }
            before_level=(unsigned)height;
        }
        before=(struct extent_ref){.block=root,.first=extent_first(sector,before_level)};
        hash_sector(sector,before.digest);
        level=before_level;
        /* The previous root was written after its data and child metadata. */
        if ((v->features&OURFS_V7_WIDE_FILES) && bytes && offset>=old_size) {
            work->allocation_next=root+1;
        }
    }
    uint64_t span_bytes=size;
    if (reuse && old_size>span_bytes) { span_bytes=old_size; }
    if (span_bytes>ourfs_v7_write_limit(v)) { return FS_FILE_TOO_LARGE; }
    while (span_bytes>subtree_span(level)*V7_BLOCK_BYTES) {
        if (level==tree_max_level(v)) { return FS_FILE_TOO_LARGE; }
        ++level;
    }
    struct ourfs_v7_volume internal=*v;
    internal.uid=0; /* Preserve untouched bytes even on write-only descriptors. */
    struct extent_update edit={.volume=&internal,.work=work,.backing_inode=preserve && root && !reuse ? inode : NULL,
        .payload=payload,.size=size,.old_size=preserve ? old_size : 0,.offset=offset,.end=offset+bytes,.owner=id,
        .compress=(v->features&OURFS_V7_COMPRESSED) && !get64(inode+INODE_COMPRESSION_OFF)};
    r=edit_tree(&edit,0,level,before,before_level,&next);
    if (r!=FS_OK) { return r; }
    while (next.block && level && size<=subtree_span(level-1)*V7_BLOCK_BYTES) {
        unsigned char sector[OURFS_V7_SECTOR];
        r=read_extent(v,&next,sector);
        if (r!=FS_OK) { return r; }
        if (get64(sector+16)!=1) { return FS_CORRUPT; }
        r=retire_extent(v,work,id,next.block,next.first,level+1);
        if (r!=FS_OK) { return r; }
        next=index_child(sector+V7_INDEX_HDR);
        --level;
    }
    if (!reuse) {
        r=release_file(v,work,id,root);
        if (r!=FS_OK) { return r; }
    }
    put64(inode+16,size);put64(inode+24,next.block);put64(inode+INODE_RADIX,1);
    return publish_inode(v,work,id,inode);
}
