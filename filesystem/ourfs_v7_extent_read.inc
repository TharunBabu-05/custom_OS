static const unsigned char compressed_magic[8]={'O','U','R','L','Z','4',1,0};

static bool data_digest(const unsigned char *data,const unsigned char *expected)
{
    unsigned char actual[32];struct sha256 hash;
    sha256_init(&hash);sha256_update(&hash,data,V7_BLOCK_BYTES);sha256_final(&hash,actual);
    return same(actual,expected,sizeof(actual));
}

static enum fs_result compressed_block(const struct ourfs_v7_volume *v,uint64_t first,
                                      const unsigned char *digest,unsigned char *output)
{
    unsigned char stored[V7_BLOCK_BYTES],decoded[V7_BLOCK_BYTES];
    for (unsigned i=0;i<OURFS_V7_BLOCK_SECTORS;++i) {
        if (block_read(v->device,block_lba(v,first)+i,stored+i*OURFS_V7_SECTOR)!=BLOCK_OK) { return FS_IO; }
    }
    /* Raw data may begin with the compression magic. Its authenticated
     * logical digest takes precedence over interpreting the header. */
    if (data_digest(stored,digest)) { if (output) { memcpy(output,stored,sizeof(stored)); } return FS_OK; }
    uint64_t packed=get64(stored+8);size_t bytes;
    if (!same(stored,compressed_magic,8) || !packed || packed>V7_BLOCK_BYTES-16 ||
        !lz4_unpack(stored+16,(size_t)packed,decoded,sizeof(decoded),&bytes) ||
        bytes!=sizeof(decoded) || !data_digest(decoded,digest)) { return FS_CORRUPT; }
    if (output) { memcpy(output,decoded,sizeof(decoded)); }
    return FS_OK;
}

static enum fs_result checked_block(const struct ourfs_v7_volume *v,uint64_t first,
                                    const unsigned char *digest,unsigned char *output)
{
    if (v->features&OURFS_V7_COMPRESSED) { return compressed_block(v,first,digest,output); }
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
    if (checked && (v->features&OURFS_V7_COMPRESSED)) {
        unsigned char block[V7_BLOCK_BYTES];
        enum fs_result r=checked_block(v,physical,digest,block);
        if (r==FS_OK) { memcpy(output+(size_t)(at-read_offset),block+(size_t)(at-block_first_byte),(size_t)(end-at)); }
        return r;
    }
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

static enum fs_result validate_leaf_sector(const struct ourfs_v7_volume *v,struct extent_marks marks,bool shared,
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
            if (!mark_extent(marks,physical+n,logical+n,V7_DATA_TAG,shared)) { return FS_CORRUPT; }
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

static enum fs_result validate_index_node(const struct ourfs_v7_volume *v,struct extent_marks marks,bool shared,
                                          const unsigned char *sector,uint64_t expected_first,uint64_t max_end,
                                          bool check_first,uint64_t expected_level,bool check_level,bool radix)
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
        if (radix) {
            uint64_t span=subtree_span(level-1),bucket_end=c_first-c_first%span+span;
            if (i+1<count && c_end<bucket_end) { return FS_CORRUPT; }
            if (c_end>bucket_end) { c_end=bucket_end; }
        }
        if (!mark_extent(marks,c_blk,c_first,level,shared)) { return FS_CORRUPT; }
        unsigned char child[OURFS_V7_SECTOR];
        if (read_block(v,c_blk,child)!=FS_OK) { return FS_IO; }
        if (checked) {
            unsigned char dig[32];
            hash_sector(child,dig);
            if (!same(dig,row+16,sizeof(dig))) { return FS_CORRUPT; }
        }
        r=level==1 ? validate_leaf_sector(v,marks,shared,child,c_first,c_end,true,NULL) :
                     validate_index_node(v,marks,shared,child,c_first,c_end,true,level-1,true,radix);
        if (r!=FS_OK) { return r; }
    }
    return FS_OK;
}

static enum fs_result file_extents(const struct ourfs_v7_volume *v,struct extent_marks marks,
                                   uint64_t extent,uint64_t file_blocks,uint64_t radix)
{
    if (radix>1 || (radix && !(v->features&OURFS_V7_CHECKED))) { return FS_CORRUPT; }
    if (!extent) { return FS_OK; }
    if (extent<v->data || extent>=v->blocks) { return FS_CORRUPT; }
    uint64_t head=extent;
    bool shared=marks.roots && has_bit(marks.roots,extent);
    unsigned char sector[OURFS_V7_SECTOR];
    if (read_block(v,extent,sector)!=FS_OK) { return FS_IO; }
    enum fs_result r;
    if (same(sector,idx_magic,sizeof(idx_magic))) {
        uint64_t level=get64(sector+8);
        if (!file_blocks || !level || level>OURFS_V7_TREE_MAX_LEVEL ||
            !mark_extent(marks,extent,get64(sector+V7_INDEX_HDR),(unsigned)level+1,shared)) { return FS_CORRUPT; }
        if (radix && get64(sector+V7_INDEX_HDR)>=subtree_span((unsigned)level)) { return FS_CORRUPT; }
        if (radix && file_blocks>subtree_span((unsigned)level)) { file_blocks=subtree_span((unsigned)level); }
        r=validate_index_node(v,marks,shared,sector,0,file_blocks,false,0,false,radix);
    } else {
        uint64_t prior_end=0,walked=0;
        if (radix && get64(sector)) { return FS_CORRUPT; }
        if (radix && file_blocks>OURFS_V7_LEAF_ROWS) { file_blocks=OURFS_V7_LEAF_ROWS; }
        for (;;) {
            if (++walked>v->blocks) { return FS_CORRUPT; }
            if (!mark_extent(marks,extent,get64(sector+16),1,shared)) { return FS_CORRUPT; }
            r=validate_leaf_sector(v,marks,shared,sector,prior_end,file_blocks,false,&prior_end);
            if (r!=FS_OK) { return r; }
            uint64_t next=get64(sector);
            if (!next) { break; }
            if (next<v->data || next>=v->blocks) { return FS_CORRUPT; }
            extent=next;
            if (read_block(v,next,sector)!=FS_OK) { return FS_IO; }
        }
    }
    /* Only record extent head as a valid reflink root after its entire subtree passed verification. */
    if (r==FS_OK && marks.roots && !shared) { (void)set_bit(marks.roots,head); }
    return r;
}
