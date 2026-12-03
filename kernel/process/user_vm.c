#include "user_vm.h"
#include "user_abi.h"
#include "heap.h"
#include "kfile.h"
#include "mmu.h"
#include <string.h>

enum { ROOT_SLOT=USER_MMAP_BASE>>30, LEAF_PAGES=512,VM_EXEC=4 };
struct mapped_file {
    uint64_t owner,pin;
    const void *identity;
    unsigned bytes,refs;
};
struct user_vma {
    struct user_vma *next;
    struct mapped_file *file;
    uint64_t first,end,offset;
    unsigned protection,ceiling;
    bool shared;
};
struct vm_page {
    struct vm_page *next;
    const void *identity;
    uint64_t offset,physical;
    unsigned refs;
    bool dirty,counted,image;
};
struct user_vm_leaf {
    struct user_vm_leaf *next;
    uint64_t *entries;
    unsigned index,used;
    struct vm_page *pages[LEAF_PAGES];
};
static struct vm_page *file_pages,*image_pages;

void user_vm_ranges(const struct user_vm_space *vm,user_vm_emit_range emit,void *context)
{
    for (const struct user_vma *area=vm->areas;area;area=area->next) {
        emit(area->first,area->end,area->protection,area->shared,context);
    }
}

static bool rounded(uint64_t bytes,uint64_t *length)
{
    if (!bytes || bytes>USER_MMAP_SIZE) { return false; }
    *length=(bytes+PAGE_SIZE-1)&~(PAGE_SIZE-1);
    return true;
}

static bool extent(uint64_t first,uint64_t bytes,uint64_t *end)
{
    uint64_t length;
    if (!user_mmap_address(first) || first%PAGE_SIZE || !rounded(bytes,&length) ||
        length>USER_MMAP_BASE+USER_MMAP_SIZE-first) { return false; }
    *end=first+length;
    return true;
}

static bool rights(uint64_t protection)
{ return !protection || protection==UOS_READ || protection==(UOS_READ|UOS_WRITE); }

static struct user_vma *area_at(const struct user_vm_space *vm,uint64_t address)
{
    for (struct user_vma *area=vm->areas;area && area->first<=address;area=area->next) {
        if (address<area->end) { return area; }
    }
    return NULL;
}

static struct user_vm_leaf *leaf_at(const struct user_vm_space *vm,unsigned index)
{
    for (struct user_vm_leaf *leaf=vm->leaves;leaf;leaf=leaf->next) {
        if (leaf->index==index) { return leaf; }
    }
    return NULL;
}

static uint64_t leaf_base(const struct user_vm_leaf *leaf)
{ return USER_MMAP_BASE+(uint64_t)leaf->index*LEAF_PAGES*PAGE_SIZE; }

static unsigned leaf_slot(uint64_t address) { return (address>>21)&511; }
static unsigned page_slot(uint64_t address) { return (address>>12)&511; }

static uint64_t *table_page(void)
{
    uint64_t physical;
    if (!page_alloc(&physical)) { return NULL; }
    (void)page_zero(physical);
    return (void *)(uintptr_t)physical;
}

static bool release_table(uint64_t *table)
{ return !table || page_free((uintptr_t)table); }

bool user_vm_install(const struct user_vm_space *vm,uint64_t root[512])
{
    if (!vm->middle) { return true; }
    if (root[ROOT_SLOT]) { return false; }
    root[ROOT_SLOT]=(uintptr_t)vm->middle|3;
    return true;
}

bool user_vm_access(const struct user_vm_space *vm,uint64_t address,bool write)
{
    const struct user_vma *area=area_at(vm,address);
    return area && (area->protection&(write ? UOS_WRITE : UOS_READ));
}

bool user_vm_shared_word(const struct user_vm_space *vm,uint64_t address,bool write,
                         struct shared_word *word)
{
    if (address%sizeof(uint32_t)) { return false; }
    const struct user_vma *area=area_at(vm,address);
    if (!area || !area->shared || !(area->protection&(write ? UOS_WRITE : UOS_READ))) { return false; }
    uint64_t offset=area->offset+address-area->first;
    if (offset>area->file->bytes || area->file->bytes-offset<sizeof(uint32_t)) { return false; }
    *word=(struct shared_word){area->file->identity,offset};
    return true;
}

bool user_vm_private_word(const struct user_vm_space *vm,uint64_t address,bool write)
{
    const struct user_vma *area=area_at(vm,address);
    return area && !area->shared && (area->protection&(write ? UOS_WRITE : UOS_READ));
}

bool user_vm_lookup(const struct user_vm_space *vm,uint64_t address,struct user_translation *out)
{
    if (!user_mmap_address(address)) { return false; }
    const struct user_vm_leaf *leaf=leaf_at(vm,leaf_slot(address));
    uint64_t entry=leaf ? leaf->entries[page_slot(address)] : 0;
    if (!(entry&1)) { return false; }
    enum user_page_kind kind=!(entry&(1ULL<<54)) ? USER_PAGE_RX :
                            entry&(1ULL<<7) ? USER_PAGE_RO : USER_PAGE_RW;
    *out=(struct user_translation){(entry&MMU_OUTPUT_MASK)|(address&(PAGE_SIZE-1)),entry,kind};
    return true;
}

static int64_t file_error(enum fs_result result)
{
    switch (result) {
    case FS_BAD_HANDLE:return UOS_EBADF;
    case FS_ACCESS:return UOS_EACCES;
    case FS_NO_HANDLES:return UOS_ENOSPC;
    case FS_NO_MEMORY:return UOS_ENOMEM;
    case FS_READ_ONLY:return UOS_EROFS;
    case FS_BUSY:return UOS_EBUSY;
    default:return UOS_ERROR;
    }
}

int64_t user_vm_map(struct user_vm_space *vm,uint64_t *root,uint64_t address,uint64_t bytes,
                    uint64_t protection,uint64_t flags,uint64_t owner,uint64_t handle,uint64_t offset,bool allow_write)
{
    const uint64_t limit=USER_MMAP_BASE+USER_MMAP_SIZE;
    uint64_t length,end;
    bool anon=(flags&UOS_MAP_ANON)!=0,shared=(flags&UOS_MAP_SHARED)!=0;
    if (!rights(protection) || !rounded(bytes,&length) ||
        (flags&~(uint64_t)UOS_MAP_ANON)!=(shared ? UOS_MAP_SHARED : UOS_MAP_PRIVATE) ||
        (anon ? handle || offset || shared : !handle || offset%PAGE_SIZE) ||
        (root[ROOT_SLOT]!= (vm->middle ? ((uintptr_t)vm->middle|3) : 0))) { return UOS_ERROR; }
    struct user_vma **link=&vm->areas;
    if (address) {
        if (!extent(address,bytes,&end)) { return UOS_ERROR; }
        while (*link && (*link)->end<=address) { link=&(*link)->next; }
        if (*link && (*link)->first<end) { return UOS_EEXIST; }
    } else {
        address=USER_MMAP_BASE;
        while (*link && length>(*link)->first-address) { address=(*link)->end;link=&(*link)->next; }
        if (length>limit-address) { return UOS_ENOSPC; }
        end=address+length;
    }
    struct user_vma *area=kmalloc(sizeof(*area));
    if (!area) { return UOS_ENOMEM; }
    unsigned ceiling=UOS_READ|UOS_WRITE;
    struct mapped_file *backing=NULL;
    if (!anon) {
        struct kfile_status status;
        enum fs_result result=kfile_stat(owner,handle,&status);
        if (result!=FS_OK) { (void)kfree(area);return file_error(result); }
        if (offset>=status.bytes || bytes>status.bytes-offset) { (void)kfree(area);return UOS_ERROR; }
        if (shared && (!(status.flags&KFILE_WRITE) || !allow_write)) { ceiling=UOS_READ; }
        if (!(status.flags&KFILE_READ) || (protection&~(uint64_t)ceiling)) { (void)kfree(area);return UOS_EACCES; }
        backing=kmalloc(sizeof(*backing));
        if (!backing) { (void)kfree(area);return UOS_ENOMEM; }
        *backing=(struct mapped_file){.owner=(owner|(1ULL<<62)),.bytes=status.bytes,.refs=1};
        unsigned access=shared && (ceiling&UOS_WRITE) ? KFILE_READ|KFILE_WRITE : KFILE_READ;
        result=kfile_pin_mapping(owner,handle,backing->owner,access,
                                 &backing->pin,&backing->identity);
        if (result!=FS_OK) { (void)kfree(backing);(void)kfree(area);return file_error(result); }
    }
    *area=(struct user_vma){*link,backing,address,end,offset,(unsigned)protection,ceiling,shared};
    *link=area;
    return (int64_t)address;
}

static bool put_page(struct vm_page *page)
{
    if (--page->refs) { return true; }
    if (page->identity || page->image) {
        struct vm_page **link=page->image ? &image_pages : &file_pages;
        while (*link!=page) { link=&(*link)->next; }
        *link=page->next;
    }
    (void)page_zero(page->physical);
    bool clean=page_free(page->physical);
    return kfree(page) && clean;
}

static struct vm_page *new_page(enum user_vm_fault_result *result)
{
    struct vm_page *page=kmalloc(sizeof(*page));
    if (!page) { return NULL; }
    uint64_t physical;
    if (!page_alloc(&physical)) {
        *result=USER_VM_FAULT_NO_PAGES;
        (void)kfree(page);
        return NULL;
    }
    (void)page_zero(physical);
    *page=(struct vm_page){.physical=physical,.refs=1};
    return page;
}

static size_t file_bytes(const struct mapped_file *file,uint64_t offset)
{
    uint64_t remaining=file->bytes-offset;
    return remaining<PAGE_SIZE ? (size_t)remaining : PAGE_SIZE;
}

static struct vm_page *read_page(const struct user_vma *area,uint64_t address,enum user_vm_fault_result *result)
{
    if (!area->file) { return new_page(result); }
    struct mapped_file *file=area->file;
    uint64_t offset=area->offset+address-area->first;
    for (struct vm_page *p=file_pages;p;p=p->next) {
        if (p->identity==file->identity && p->offset==offset) { ++p->refs;return p; }
    }
    struct vm_page *page=new_page(result);
    if (!page) { return NULL; }
    size_t bytes=file_bytes(file,offset),got;
    if (kfile_pread(file->owner,file->pin,(void *)(uintptr_t)page->physical,bytes,offset,&got)!=FS_OK || got!=bytes) {
        (void)put_page(page);return NULL;
    }
    page->identity=file->identity;page->offset=offset;page->next=file_pages;file_pages=page;
    return page;
}

static uint64_t descriptor(const struct vm_page *page,unsigned protection)
{
    if (!protection) { return 0; }
    uint64_t entry=mmu_page_descriptor(page->physical,protection&UOS_WRITE ? MMU_RW : MMU_RO)|(1ULL<<6)|(1ULL<<11);
    return protection&VM_EXEC ? entry&~(1ULL<<54) : entry;
}

static struct user_vm_leaf *new_leaf(unsigned index,enum user_vm_fault_result *result)
{
    struct user_vm_leaf *leaf=kmalloc(sizeof(*leaf));
    if (!leaf) { return NULL; }
    leaf->entries=table_page();
    if (!leaf->entries) {
        if (result) { *result=USER_VM_FAULT_NO_PAGES; }
        (void)kfree(leaf);
        return NULL;
    }
    leaf->index=index;
    return leaf;
}

static bool free_leaf(struct user_vm_leaf *leaf)
{
    bool clean=release_table(leaf->entries);
    return kfree(leaf) && clean;
}

enum user_vm_fault_result user_vm_fault(struct user_vm_space *vm,uint64_t *root,uint8_t asid,
                                        uint64_t address,bool write,unsigned available)
{
    const struct user_vma *area=area_at(vm,address);
    if (!area || !(area->protection&(write ? UOS_WRITE : UOS_READ))) { return USER_VM_FAULT_DENIED; }
    unsigned index=leaf_slot(address),slot=page_slot(address);
    struct user_vm_leaf *leaf=leaf_at(vm,index),*fresh=NULL;
    struct vm_page *old=leaf ? leaf->pages[slot] : NULL;
    uint64_t *middle=vm->middle;
    if (!old && available<1u+!leaf+!middle) { return USER_VM_FAULT_DENIED; }
    if (!middle && !(middle=table_page())) { return USER_VM_FAULT_NO_PAGES; }
    enum user_vm_fault_result result=USER_VM_FAULT_DENIED;
    if (!leaf && !(leaf=fresh=new_leaf(index,&result))) { goto fail; }
    struct vm_page *page=old ? old : read_page(area,address,&result);
    if (!page) { goto fail; }
    if (write && !area->shared && (page->identity || page->refs>1)) {
        struct vm_page *private=new_page(&result);
        if (!private) { if (!old) { (void)put_page(page); }goto fail; }
        memcpy((void *)(uintptr_t)private->physical,(const void *)(uintptr_t)page->physical,PAGE_SIZE);
        if (!old) { (void)put_page(page); }
        page=private;
    }
    /* Change a valid descriptor via break-before-make before releasing
     * any old backing. Every slice of this ASID is already quiescent. */
    if (leaf->entries[slot]) { leaf->entries[slot]=0;if (asid) { mmu_invalidate_asid(asid); } }
    leaf->entries[slot]=descriptor(page,write ? UOS_READ|UOS_WRITE : area->protection&(UOS_READ|VM_EXEC));
    leaf->pages[slot]=page;
    if (write && area->shared) { page->dirty=true; }
    if (!old) { ++vm->resident;++leaf->used; }
    if (fresh) {
        leaf->next=vm->leaves;vm->leaves=leaf;
        middle[index]=(uintptr_t)leaf->entries|3;
        ++vm->table_pages;
    }
    if (!vm->middle) {
        vm->middle=middle;
        root[ROOT_SLOT]=(uintptr_t)middle|3;
        ++vm->table_pages;
    }
    if (asid) { mmu_invalidate_asid(asid); }
    return !old || old==page || put_page(old) ? USER_VM_FAULT_OK : USER_VM_FAULT_DENIED;
fail:
    if (fresh) { (void)free_leaf(fresh); }
    if (middle!=vm->middle) { (void)release_table(middle); }
    return result;
}

static bool same_image_page(uint64_t a,uint64_t b)
{
    const uint64_t *left=(const void *)(uintptr_t)a,*right=(const void *)(uintptr_t)b;
    for (unsigned i=0;i<PAGE_SIZE/sizeof(*left);++i) {
        if (left[i]!=right[i]) { return false; }
    }
    return true;
}
static void share_image_page(struct user_vm_space *vm,uint64_t address,unsigned protection)
{
    struct user_vm_leaf *leaf=leaf_at(vm,leaf_slot(address));
    unsigned slot=page_slot(address);
    struct vm_page *page=leaf->pages[slot];
    for (struct vm_page *candidate=image_pages;candidate;candidate=candidate->next) {
        if (!same_image_page(page->physical,candidate->physical)) { continue; }
        ++candidate->refs;leaf->pages[slot]=candidate;
        leaf->entries[slot]=descriptor(candidate,protection);
        if (protection&VM_EXEC) { mmu_clean_user_code(candidate->physical); }
        (void)put_page(page);
        return;
    }
    page->image=true;page->next=image_pages;image_pages=page;
}
unsigned user_vm_image_shared(unsigned *references)
{
    unsigned pages=0;*references=0;
    for (const struct vm_page *page=image_pages;page;page=page->next) { ++pages;*references+=page->refs; }
    return pages;
}
bool user_vm_load_segment(struct user_vm_space *vm,uint64_t *root,const struct app_segment *segment,
                          const unsigned char *file,bool share)
{
    bool write=(segment->flags&APP_PF_W)!=0,execute=(segment->flags&APP_PF_X)!=0;
    unsigned protection=UOS_READ|(write ? UOS_WRITE : 0);
    if (user_vm_map(vm,root,segment->vaddr,segment->memsz,protection,UOS_MAP_ANON|UOS_MAP_PRIVATE,
                    0,0,0,false)<0) { return false; }
    struct user_vma *area=area_at(vm,segment->vaddr);
    area->ceiling=area->protection=protection|(execute ? VM_EXEC : 0);
    for (uint64_t at=0;at<segment->filesz;at+=PAGE_SIZE) {
        uint64_t va=segment->vaddr+at;
        if (user_vm_fault(vm,root,0,va,write,UINT32_MAX)!=USER_VM_FAULT_OK) { return false; }
        struct user_translation mapping;
        if (!user_vm_lookup(vm,va,&mapping)) { return false; }
        size_t bytes=segment->filesz-at<PAGE_SIZE ? (size_t)(segment->filesz-at) : PAGE_SIZE;
        memcpy((void *)(uintptr_t)mapping.physical,file+segment->offset+at,bytes);
        if (execute) { mmu_clean_user_code(mapping.physical); }
        if (share && !write) { share_image_page(vm,va,area->protection); }
    }
    return true;
}
bool user_vm_discardable(const struct user_vm_space *vm)
{
    for (const struct user_vm_leaf *leaf=vm->leaves;leaf;leaf=leaf->next) {
        for (unsigned i=0;i<LEAF_PAGES;++i) {
            const struct vm_page *page=leaf->pages[i];
            if (page && page->dirty) { return false; }
        }
    }
    return true;
}
bool user_vm_move_page(struct user_vm_space *vm,uint8_t asid,uint64_t source,uint64_t destination)
{
    for (struct user_vm_leaf *leaf=vm->leaves;leaf;leaf=leaf->next) {
        for (unsigned i=0;i<LEAF_PAGES;++i) {
            struct vm_page *page=leaf->pages[i];
            if (!page || page->physical!=source || page->refs!=1 || page->identity || page->image ||
                (leaf->entries[i] && !(leaf->entries[i]&(1ULL<<54)))) { continue; }
            if (destination) {
                uint64_t entry=leaf->entries[i];
                leaf->entries[i]=0;
                mmu_invalidate_asid(asid);
                memcpy((void *)(uintptr_t)destination,(const void *)(uintptr_t)source,PAGE_SIZE);
                page->physical=destination;
                if (entry) {
                    leaf->entries[i]=(entry&~MMU_OUTPUT_MASK)|destination;
                    mmu_invalidate_asid(asid);
                }
            }
            return true;
        }
    }
    return false;
}

static bool covered(const struct user_vm_space *vm,uint64_t first,uint64_t end,unsigned protection)
{
    for (const struct user_vma *area=area_at(vm,first);area && area->first<=first;area=area->next) {
        if (protection&~area->ceiling) { return false; }
        first=area->end;
        if (first>=end) { return true; }
    }
    return false;
}

static bool leaf_range(const struct user_vm_leaf *leaf,uint64_t first,uint64_t end,unsigned *low,unsigned *high)
{
    uint64_t base=leaf_base(leaf),limit=base+LEAF_PAGES*PAGE_SIZE;
    if (base>=end || limit<=first) { return false; }
    *low=first>base ? (unsigned)((first-base)/PAGE_SIZE) : 0;
    *high=end<limit ? (unsigned)((end-base)/PAGE_SIZE) : LEAF_PAGES;
    return true;
}

static enum fs_result sync_area(const struct user_vm_space *vm,const struct user_vma *area,uint64_t first,uint64_t end)
{
    const struct mapped_file *file=area->file;
    if (!area->shared || !(area->ceiling&UOS_WRITE)) { return FS_OK; }
    bool wrote=false;
    for (const struct user_vm_leaf *leaf=vm->leaves;leaf;leaf=leaf->next) {
        unsigned low,high;
        if (!leaf_range(leaf,first,end,&low,&high)) { continue; }
        for (unsigned i=low;i<high;++i) {
            const struct vm_page *page=leaf->pages[i];
            if (!page || !page->dirty) { continue; }
            enum fs_result result=kfile_write_mapping(file->owner,file->pin,(const void *)(uintptr_t)page->physical,
                                                       file_bytes(file,page->offset),page->offset);
            if (result!=FS_OK) { return result; }
            /* A writable alias can store again without a fault. Keep this
             * page eligible for subsequent writeback while it is resident. */
            wrote=true;
        }
    }
    return wrote ? kfile_sync_mapping(file->owner,file->pin) : FS_OK;
}

int64_t user_vm_sync(const struct user_vm_space *vm,uint64_t first,uint64_t bytes)
{
    uint64_t end;
    if (!extent(first,bytes,&end)) { return UOS_ERROR; }
    if (!covered(vm,first,end,0)) { return UOS_ENOENT; }
    for (const struct user_vma *area=area_at(vm,first);area && first<end;area=area->next) {
        enum fs_result result=sync_area(vm,area,first,area->end<end ? area->end : end);
        if (result!=FS_OK) { return file_error(result); }
        first=area->end;
    }
    return 0;
}

static void split_area(struct user_vma *area,uint64_t cut,struct user_vma *right)
{
    *right=*area;
    right->first=cut;right->offset+=cut-area->first;
    area->end=cut;area->next=right;
    if (area->file) { ++area->file->refs; }
}

static bool split_range(struct user_vm_space *vm,uint64_t first,uint64_t end)
{
    struct user_vma *left=area_at(vm,first),*right=area_at(vm,end-1);
    bool split_first=first!=left->first,split_end=end!=right->end;
    struct user_vma *low=split_first ? kmalloc(sizeof(*low)) : NULL;
    struct user_vma *high=split_end ? kmalloc(sizeof(*high)) : NULL;
    if ((split_first && !low) || (split_end && !high)) { (void)kfree(low);(void)kfree(high);return false; }
    if (low) {
        split_area(left,first,low);
        if (right==left) { right=low; }
    }
    if (high) { split_area(right,end,high); }
    return true;
}

static void protect_pages(struct user_vm_space *vm,uint8_t asid,uint64_t first,uint64_t end,unsigned protection)
{
    bool changed=false;
    for (struct user_vm_leaf *leaf=vm->leaves;leaf;leaf=leaf->next) {
        unsigned low,high;
        if (!leaf_range(leaf,first,end,&low,&high)) { continue; }
        for (unsigned i=low;i<high;++i) {
            if (leaf->entries[i]) { leaf->entries[i]=0;changed=true; }
        }
    }
    if (changed) { mmu_invalidate_asid(asid); }
    if (!protection) { return; }
    for (struct user_vm_leaf *leaf=vm->leaves;leaf;leaf=leaf->next) {
        unsigned low,high;
        if (!leaf_range(leaf,first,end,&low,&high)) { continue; }
        for (unsigned i=low;i<high;++i) {
            if (leaf->pages[i]) { leaf->entries[i]=descriptor(leaf->pages[i],UOS_READ);changed=true; }
        }
    }
    if (changed) { mmu_invalidate_asid(asid); }
}

int64_t user_vm_protect(struct user_vm_space *vm,uint8_t asid,uint64_t address,uint64_t bytes,uint64_t protection)
{
    uint64_t end;
    if (!extent(address,bytes,&end) || !rights(protection)) { return UOS_ERROR; }
    if (!covered(vm,address,end,0)) { return UOS_ENOENT; }
    if (!covered(vm,address,end,(unsigned)protection)) { return UOS_EACCES; }
    if (!split_range(vm,address,end)) { return UOS_ENOMEM; }
    for (struct user_vma *area=area_at(vm,address);area && area->first<end;area=area->next) {
        area->protection=(unsigned)protection;
    }
    protect_pages(vm,asid,address,end,(unsigned)protection);
    return 0;
}

static bool free_area(struct user_vma *area)
{
    struct mapped_file *file=area->file;
    bool clean=true;
    if (file && !--file->refs) {
        clean=kfile_close(file->owner,file->pin)==FS_OK;
        clean=kfree(file) && clean;
    }
    return kfree(area) && clean;
}

int64_t user_vm_unmap(struct user_vm_space *vm,uint64_t *root,uint8_t asid,uint64_t first,uint64_t bytes)
{
    uint64_t end;
    if (!extent(first,bytes,&end)) { return UOS_ERROR; }
    int64_t result=user_vm_sync(vm,first,bytes);
    if (result) { return result; }
    if (!split_range(vm,first,end)) { return UOS_ENOMEM; }
    bool changed=false,clean=true;
    for (struct user_vm_leaf *leaf=vm->leaves;leaf;leaf=leaf->next) {
        unsigned low,high;
        if (!leaf_range(leaf,first,end,&low,&high)) { continue; }
        for (unsigned i=low;i<high;++i) {
            if (!leaf->pages[i]) { continue; }
            leaf->entries[i]=0;--leaf->used;--vm->resident;changed=true;
        }
        if (!leaf->used) { vm->middle[leaf->index]=0; }
    }
    if (!vm->resident) { root[ROOT_SLOT]=0; }
    if (changed) { mmu_invalidate_asid(asid); }
    struct user_vm_leaf **leaf_link=&vm->leaves;
    while (*leaf_link) {
        struct user_vm_leaf *leaf=*leaf_link;
        unsigned low,high;
        if (leaf_range(leaf,first,end,&low,&high)) {
            for (unsigned i=low;i<high;++i) {
                if (leaf->pages[i]) { clean=put_page(leaf->pages[i]) && clean;leaf->pages[i]=NULL; }
            }
        }
        if (!leaf->used) { *leaf_link=leaf->next;clean=free_leaf(leaf) && clean;--vm->table_pages; }
        else { leaf_link=&leaf->next; }
    }
    if (!vm->resident && vm->middle) {
        clean=release_table(vm->middle) && clean;vm->middle=NULL;--vm->table_pages;
    }
    struct user_vma **link=&vm->areas;
    while (*link && (*link)->first<first) { link=&(*link)->next; }
    while (*link && (*link)->first<end) {
        struct user_vma *area=*link;
        *link=area->next;clean=free_area(area) && clean;
    }
    return clean ? 0 : UOS_ERROR;
}

bool user_vm_destroy(struct user_vm_space *vm,bool sync)
{
    bool clean=true;
    for (const struct user_vma *area=vm->areas;sync && area;area=area->next) {
        clean=(sync_area(vm,area,area->first,area->end)==FS_OK) && clean;
    }
    while (vm->leaves) {
        struct user_vm_leaf *leaf=vm->leaves;
        vm->leaves=leaf->next;
        for (unsigned i=0;i<LEAF_PAGES;++i) {
            if (leaf->pages[i]) { clean=put_page(leaf->pages[i]) && clean; }
        }
        clean=free_leaf(leaf) && clean;
    }
    clean=release_table(vm->middle) && clean;
    while (vm->areas) {
        struct user_vma *area=vm->areas;
        vm->areas=area->next;clean=free_area(area) && clean;
    }
    *vm=(struct user_vm_space){0};
    return clean;
}

bool user_vm_restrict(struct user_vm_space *vm,uint8_t asid)
{
    for (const struct user_vma *area=vm->areas;area;area=area->next) {
        if (sync_area(vm,area,area->first,area->end)!=FS_OK) { return false; }
    }
    for (struct user_vma *area=vm->areas;area;area=area->next) {
        if (!area->shared) { continue; }
        area->ceiling&=~UOS_WRITE;
        if (!(area->protection&UOS_WRITE)) { continue; }
        area->protection&=~UOS_WRITE;
        protect_pages(vm,asid,area->first,area->end,area->protection);
    }
    return true;
}

bool user_vm_clone(struct user_vm_space *target,uint64_t *root,const struct user_vm_space *source)
{
    struct user_vma **link=&target->areas;
    for (const struct user_vma *area=source->areas;area;area=area->next) {
        struct user_vma *copy=kmalloc(sizeof(*copy));
        if (!copy) { goto fail; }
        *copy=*area;copy->next=NULL;
        if (copy->file) { ++copy->file->refs; }
        *link=copy;link=&copy->next;
    }
    if (source->middle && !(target->middle=table_page())) { goto fail; }
    target->table_pages=target->middle!=NULL;
    for (const struct user_vm_leaf *leaf=source->leaves;leaf;leaf=leaf->next) {
        struct user_vm_leaf *copy=new_leaf(leaf->index,NULL);
        if (!copy) { goto fail; }
        copy->next=target->leaves;target->leaves=copy;
        target->middle[copy->index]=(uintptr_t)copy->entries|3;++target->table_pages;
        for (unsigned i=0;i<LEAF_PAGES;++i) {
            struct vm_page *page=leaf->pages[i];
            if (!page) { continue; }
            const struct user_vma *area=area_at(source,leaf_base(leaf)+i*PAGE_SIZE);
            ++page->refs;
            copy->pages[i]=page;
            copy->entries[i]=area->shared ? leaf->entries[i] : descriptor(page,area->protection&(UOS_READ|VM_EXEC));
            ++copy->used;++target->resident;
        }
    }
    if (user_vm_install(target,root)) { return true; }
fail:
    (void)user_vm_destroy(target,false);
    return false;
}

void user_vm_cow_parent(struct user_vm_space *vm,uint8_t asid)
{
    for (const struct user_vma *area=vm->areas;area;area=area->next) {
        if (!area->shared && (area->protection&UOS_WRITE)) {
            protect_pages(vm,asid,area->first,area->end,UOS_READ);
        }
    }
}

unsigned user_vm_mark_owned(const struct user_vm_space *space,bool mark)
{
    unsigned pages=mark ? space->table_pages : 0;
    for (const struct user_vm_leaf *leaf=space->leaves;leaf;leaf=leaf->next) {
        for (unsigned i=0;i<LEAF_PAGES;++i) {
            struct vm_page *page=leaf->pages[i];
            if (!page) { continue; }
            if (mark && !page->counted) { ++pages; }
            page->counted=mark;
        }
    }
    return pages;
}
unsigned user_vm_owned_pages(const struct user_vm_space *const *spaces,unsigned count)
{
    unsigned pages=0;
    for (unsigned i=0;i<count;++i) { pages+=user_vm_mark_owned(spaces[i],true); }
    for (unsigned i=0;i<count;++i) { (void)user_vm_mark_owned(spaces[i],false); }
    return pages;
}
