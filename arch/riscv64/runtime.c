#include "virt.h"
#include "rv_hv.h"
#include "app_args.h"
#include "cpu.h"
#include "crypto.h"
#include "elf_app.h"
#include "fat32.h"
#include "heap.h"
#include "platform_boot.h"
#include "virtio_mmio.h"
#include "ourfs_v7.h"
#include "persist.h"
#include "record_locks.h"
#include "sha256.h"
#include "tcp.h"
#include "udp.h"
#include "user_abi.h"
#include "virtio_rng.h"
#include <string.h>

enum { IMAGE_PAGES=192,MMAP_FIRST=IMAGE_PAGES+1,STACK_PAGES=16,USER_SLOTS=512,
       STACK_FIRST=USER_SLOTS-STACK_PAGES,MMAP_END=STACK_FIRST-1,
       JIT_MAX_PAGES=16,RV_REGION_MAX=16,RV_PI_MAX=16,
       DEPTH=4, HANDLES=8, USER_R=2,USER_W=4,USER_X=8,USER_COW=1<<8,BOOT_CWD=-1,DATA_CWD=-2,
       PIPE_BYTES=4096,PIPE_SLICE_MS=5,RV_TCP_FD_FIRST=4,
       LIB_PAGES=48,LIB_FIRST=IMAGE_PAGES-LIB_PAGES };
#define USER_TOP (RV_USER_CODE+USER_SLOTS*RV_PAGE)
#define IMAGE_END (RV_USER_CODE+IMAGE_PAGES*RV_PAGE)
#define LIB_BASE (RV_USER_CODE+LIB_FIRST*RV_PAGE)

struct rv_fpu_state {
    uint64_t f[32];
    uint32_t fcsr,pad;
};
struct rv_region {
    uint64_t base;
    uint32_t pages;
    uint8_t rights;
    bool used,jit,shared,file;
};
struct file {
    struct fat32_entry entry;
    char path[RAMFS_PATH_MAX];
    uint8_t *buf;
    size_t size,offset,capacity;
    uint32_t flags;
    unsigned numbered,record_inode;
    bool fat,data,writable,live;
    bool v7;
};
struct rv_pipe {
    unsigned char bytes[PIPE_BYTES];
    unsigned head,used;
    bool writer_closed,reader_closed;
};
enum pipe_wait { PIPE_READY,PIPE_READ_WAIT,PIPE_WRITE_WAIT,PIPE_NET_WAIT,PIPE_RECORD_WAIT,PIPE_FINISHED };
struct pipe_output {
    struct ourfs_v7_mutation *work;
    unsigned inode;
    uint32_t offset;
    size_t used;
    int64_t error;
    char buffer[RV_PAGE];
};
struct app {
    _Alignas(RV_PAGE) uint64_t root[512],middle[512],leaf[512];
    struct rv_fpu_state fpu;
    struct rv_region regions[RV_REGION_MAX];
    uint64_t pi_locks[RV_PI_MAX];
    uint64_t tcp_fds[UOS_NUMBERED_FD_MAX-RV_TCP_FD_FIRST];
    uint64_t entry,child,deadline,record_until;
    struct app_args args;
    unsigned char image_sha256[32];
    struct uos_child_core fault,child_fault;
    struct file files[HANDLES];
    int cwd,status,child_status;
    char data_cwd[RAMFS_PATH_MAX];
    struct rv_pipe *reader,*writer;
    uint64_t context[32];
    enum pipe_wait pipe_wait;
    size_t write_needed,output_size;
    uint64_t user_entered,user_trapped;
    uint64_t network_until,network_next;
    unsigned network_irqs,network_generation;
    unsigned input_file,closed_streams;
    char *output;
    struct pipe_output *staged_output;
    bool streaming,resumed,finished,deferred;
    bool output_full;
    bool hv_fd,child_pending,record_interrupted;
};

static struct app apps[DEPTH];
static struct record_locks file_records;
static struct app stages_pool[UOS_PIPE_STAGES];
static struct rv_pipe rings[UOS_PIPE_STAGES-1];
static bool pipeline_live;
static const char *pipeline_destination;
static struct app *running[RV_HARTS];
static struct fat32_volume boot;
static struct persist_volume data_volume;
static struct block_device v7_device;
static struct ourfs_v7_volume v7_volume;
static bool v7_failed;
static const uint64_t *shared_root;
static uint64_t next_pid=1;
static unsigned owner_hart;
static bool worker_online;
static unsigned worker_dispatches,pipeline_overlaps,preempted_harts;
static unsigned network_generation,network_parks;
static bool skip_lf;
/* The runtime and its user page tables are currently owned by one hart. */
static uint8_t user_page_refs[RV_ARENA_BYTES/RV_PAGE];
static unsigned cow_copies,cow_promotions;
/* Cache entries are weak references. The final mapping clears its entry. */
static uint64_t library_pages[LIB_PAGES];
static unsigned library_text_reuses,library_rodata_reuses;

static uint64_t pte(uint64_t address) { return address>>2; }
static uint64_t slot_pa(const struct app *app,unsigned slot)
{ return (app->leaf[slot]>>10)<<12; }
static uint8_t *user_refs(uint64_t physical)
{
    if (physical<RV_ARENA || physical-RV_ARENA>=RV_ARENA_BYTES || physical%RV_PAGE) {
        rv_fail("RV64 user page outside arena");
    }
    return &user_page_refs[(physical-RV_ARENA)/RV_PAGE];
}
static uint64_t alloc_user_page(void)
{
    uint64_t physical;
    if (!page_alloc(&physical)) { return 0; }
    uint8_t *refs=user_refs(physical);
    if (*refs) { rv_fail("RV64 user page allocated twice"); }
    *refs=1;
    return physical;
}
static void release_user_page(uint64_t physical)
{
    uint8_t *refs=user_refs(physical);
    if (!*refs) { rv_fail("RV64 user page reference underflow"); }
    if (--*refs) { return; }
    memset((void *)(uintptr_t)physical,0,RV_PAGE);
    if (!page_free(physical)) { rv_fail("RV64 user page leak"); }
}
static void map_page_pa(struct app *app,unsigned slot,uint64_t physical,unsigned flags)
{
    app->leaf[slot]=pte(physical)|0xd1|flags;
}
static uint64_t alloc_slot_page(struct app *app,unsigned slot,unsigned flags)
{
    if (slot>=USER_SLOTS || (app->leaf[slot]&1)) { return 0; }
    uint64_t pa=alloc_user_page();
    if (!pa) { return 0; }
    memset((void *)(uintptr_t)pa,0,RV_PAGE);
    map_page_pa(app,slot,pa,flags);
    return pa;
}
static void unmap_slot_page(struct app *app,unsigned slot)
{
    if (slot>=USER_SLOTS || !(app->leaf[slot]&1)) { return; }
    uint64_t pa=slot_pa(app,slot);
    app->leaf[slot]=0;
    if (slot>=LIB_FIRST && slot<IMAGE_PAGES && library_pages[slot-LIB_FIRST]==pa && *user_refs(pa)==1) {
        library_pages[slot-LIB_FIRST]=0;
    }
    release_user_page(pa);
}
static bool make_private(struct app *app,unsigned slot)
{
    uint64_t entry=app->leaf[slot];
    if (!(entry&USER_COW)) { return true; }
    uint64_t physical=slot_pa(app,slot);
    if (*user_refs(physical)>1) {
        uint64_t page=alloc_user_page();
        if (!page) { return false; }
        memcpy((void *)(uintptr_t)page,(const void *)(uintptr_t)physical,RV_PAGE);
        release_user_page(physical);
        physical=page;
        ++cow_copies;
    } else { ++cow_promotions; }
    map_page_pa(app,slot,physical,(unsigned)(entry&USER_R)|USER_W);
    uintptr_t va=RV_USER_CODE+(uint64_t)slot*RV_PAGE;
    __asm__ volatile("sfence.vma %0,zero" :: "r"(va) : "memory");
    return true;
}
static bool check_user_range(const struct app *app,uint64_t address,size_t size,unsigned rights)
{
    if (address<RV_USER_CODE) { return false; }
    uint64_t offset=address-RV_USER_CODE;
    if (offset>=(uint64_t)USER_SLOTS*RV_PAGE || size>(uint64_t)USER_SLOTS*RV_PAGE-offset) { return false; }
    uint64_t end=(offset+(size ? size-1 : 0))/RV_PAGE;
    for (uint64_t i=offset/RV_PAGE;i<=end;++i) {
        uint64_t entry=app->leaf[i];
        if (entry&USER_COW) { entry|=USER_W; }
        if ((entry&(1|rights))!=(1|rights)) { return false; }
    }
    return true;
}
static bool copy_from_user(const struct app *app,void *dst,uint64_t address,size_t size)
{
    if (!check_user_range(app,address,size,USER_R)) { return false; }
    uint8_t *out=dst;
    uint64_t offset=address-RV_USER_CODE;
    for (size_t done=0;done<size;) {
        unsigned slot=(unsigned)((offset+done)/RV_PAGE);
        size_t page_off=(size_t)((offset+done)%RV_PAGE);
        size_t chunk=RV_PAGE-page_off;
        if (chunk>size-done) { chunk=size-done; }
        memcpy(out+done,(const void *)(uintptr_t)(slot_pa(app,slot)+page_off),chunk);
        done+=chunk;
    }
    return true;
}
static int64_t prepare_user_write(struct app *app,uint64_t address,size_t size)
{
    if (!check_user_range(app,address,size,USER_R|USER_W)) { return UOS_EFAULT; }
    if (size) {
        uint64_t offset=address-RV_USER_CODE;
        for (uint64_t i=offset/RV_PAGE;i<=(offset+size-1)/RV_PAGE;++i) {
            if (!make_private(app,(unsigned)i)) { return UOS_ENOMEM; }
        }
    }
    return 0;
}
static bool copy_to_user(struct app *app,uint64_t address,const void *src,size_t size)
{
    if (prepare_user_write(app,address,size)<0) { return false; }
    const uint8_t *in=src;
    uint64_t offset=address-RV_USER_CODE;
    for (size_t done=0;done<size;) {
        unsigned slot=(unsigned)((offset+done)/RV_PAGE);
        size_t page_off=(size_t)((offset+done)%RV_PAGE);
        size_t chunk=RV_PAGE-page_off;
        if (chunk>size-done) { chunk=size-done; }
        memcpy((void *)(uintptr_t)(slot_pa(app,slot)+page_off),in+done,chunk);
        done+=chunk;
    }
    return true;
}
static bool equals(const char *a,const char *b)
{
    while (*a && *a==*b) { ++a;++b; }
    return *a==*b;
}
static bool path_copy(struct app *app,uint64_t address,uint64_t length,char path[RAMFS_PATH_MAX])
{
    if (!length || length>=RAMFS_PATH_MAX) { return false; }
    if (!copy_from_user(app,path,address,(size_t)length)) { return false; }
    for (size_t i=0;i<length;++i) {
        if (!path[i]) { return false; }
    }
    path[length]=0;
    return true;
}
static const char *boot_path(const struct app *app,const char *path)
{
    static const char prefix[]="/boot";
    unsigned i=0;
    while (prefix[i] && prefix[i]==path[i]) { ++i; }
    if (!prefix[i] && (!path[i] || path[i]=='/')) { return path[i] ? path+i : "/"; }
    return app->cwd==BOOT_CWD && path[0]!='/' ? path : NULL;
}
static size_t text_length(const char *text)
{
    size_t n=0;
    while (text[n]) { ++n; }
    return n;
}
static bool data_route(const struct app *app,const char *path)
{
    const char prefix[]="/data";
    unsigned i=0;
    while (prefix[i] && path[i]==prefix[i]) { ++i; }
    return (!prefix[i] && (!path[i] || path[i]=='/')) || (app->cwd==DATA_CWD && path[0]!='/');
}
static const char *data_path(const struct app *app,const char *path,char result[RAMFS_PATH_MAX])
{
    unsigned length=0;
    if (path[0]=='/') { path+=5; }
    else {
        length=(unsigned)text_length(app->data_cwd);
        if (length==1) { length=0; }
        memcpy(result,app->data_cwd,length);
    }
    while (*path) {
        while (*path=='/') { ++path; }
        if (!*path) { break; }
        const char *part=path;
        unsigned n=0;
        while (*path && *path!='/') { ++path;++n; }
        if (n==1 && part[0]=='.') { continue; }
        if (n==2 && part[0]=='.' && part[1]=='.') {
            while (length && result[--length]!='/') {}
            continue;
        }
        if (n>31 || length+n+1>=RAMFS_PATH_MAX) { return NULL; }
        result[length++]='/';
        memcpy(result+length,part,n);length+=n;
    }
    if (!length) { result[length++]='/'; }
    result[length]=0;
    return result;
}

static int64_t data_error(enum fs_result r)
{
    if (r==FS_OK) { return 0; }
    if (r==FS_NOT_FOUND) { return UOS_ENOENT; }
    if (r==FS_READ_ONLY || r==FS_ACCESS) { return UOS_EACCES; }
    if (r==FS_NO_NODES || r==FS_NO_SPACE || r==FS_FILE_TOO_LARGE) { return UOS_ENOSPC; }
    if (r==FS_NO_MEMORY) { return UOS_ENOMEM; }
    if (r==FS_EXISTS) { return UOS_EEXIST; }
    return UOS_ERROR;
}

static enum fs_result mount_v7(const struct block_device *device)
{
    unsigned char sector[OURFS_V7_SECTOR];
    uint32_t first,sectors;
    if (block_read(device,0,sector)!=BLOCK_OK) { return FS_IO; }
    enum fs_result r=persist_data_partition(sector,device->sectors,&first,&sectors);
    if (r!=FS_OK) { return r; }
    if (block_read(device,first,sector)!=BLOCK_OK) { return FS_IO; }
    if (!crypto_equal(sector,"OUROSFV7",8)) { return FS_UNSUPPORTED; }
    v7_device=*device;
    v7_device.cached=false;
    v7_device.sectors=(uint64_t)first+sectors;
    struct ourfs_v7_volume volume;
    r=ourfs_v7_volume_open(&volume,&v7_device,first);
    if (r!=FS_OK) { return r; }
    bool pending;
    r=ourfs_v7_check(&volume.journal,&pending);
    if (r==FS_OK && pending) {
        if (!v7_device.write || !v7_device.flush) { return FS_READ_ONLY; }
        r=ourfs_v7_replay(&volume.journal);
        if (r==FS_OK) { rv_print("PASS: RV64 replayed the OurFS v7 redo journal.\n"); }
    }
    if (r!=FS_OK) { return r; }
    if (volume.features&OURFS_V7_LARGE_INDEX) {
        struct ourfs_v7_mutation *work=kmalloc(sizeof(*work));
        if (!work) { return FS_NO_MEMORY; }
        r=ourfs_v7_resume(&volume,work);
        (void)kfree(work);
        if (r!=FS_OK) { return r; }
    }
    size_t bytes=ourfs_v7_workspace(&volume);
    void *workspace=bytes ? kmalloc(bytes) : NULL;
    if (bytes && !workspace) { return FS_NO_MEMORY; }
    r=ourfs_v7_validate(&volume,workspace,bytes);
    (void)kfree(workspace);
    if (r==FS_OK && (volume.features&OURFS_V7_CHECKED) && v7_device.write && v7_device.flush) {
        struct ourfs_v7_mutation *work=kmalloc(sizeof(*work));
        if (!work) { return FS_NO_MEMORY; }
        r=ourfs_v7_reap_all(&volume,work);
        (void)kfree(work);
    }
    if (r==FS_OK) { v7_volume=volume; }
    return r;
}

static bool v7_writable(void)
{ return (v7_volume.features&OURFS_V7_CHECKED) && v7_device.write && v7_device.flush && !v7_failed; }

static bool data_writable(void)
{ return v7_volume.inode_count ? v7_writable() : data_volume.ready && data_volume.device.write; }

static enum fs_result data_sync(void)
{
    if (v7_volume.inode_count) {
        if (v7_failed) { return FS_IO; }
        if (v7_writable() && block_flush(&v7_device)!=BLOCK_OK) { v7_failed=true;return FS_IO; }
        return FS_OK;
    }
    return data_volume.ready ? persist_sync(&data_volume) : FS_OK;
}

static enum fs_result data_read(const char *path,size_t offset,void *out,size_t count,size_t *got)
{
    if (!v7_volume.inode_count) { return persist_read(&data_volume,path,(uint32_t)offset,out,count,got); }
    enum fs_result r=ourfs_v7_read(&v7_volume,path,offset,out,count,got);
    if (r==FS_CORRUPT || r==FS_IO) { v7_failed=true; }
    return r;
}

static enum fs_result data_list(const char *path,ramfs_emit emit,void *context)
{
    return v7_volume.inode_count ? ourfs_v7_list(&v7_volume,path,emit,context) :
        persist_list(&data_volume,path,emit,context);
}

static enum fs_result v7_replace(const char *path,size_t size,size_t offset,const void *bytes,size_t count,bool preserve)
{
    if (!v7_writable()) { return v7_failed ? FS_IO : FS_READ_ONLY; }
    struct ourfs_v7_mutation *work=kmalloc(sizeof(*work));
    if (!work) { return FS_NO_MEMORY; }
    enum fs_result r=ourfs_v7_replace(&v7_volume,work,path,size,offset,bytes,count,preserve);
    (void)kfree(work);
    if (r==FS_IO || r==FS_CORRUPT) { v7_failed=true; }
    return r;
}

static enum fs_result data_replace(const char *path,const void *bytes,size_t count)
{
    return v7_volume.inode_count ? v7_replace(path,count,0,bytes,count,false) :
        persist_write(&data_volume,path,bytes,count,false);
}

static enum fs_result data_namespace(uint64_t call,const char *path,const char *target,bool directory)
{
    if (!v7_volume.inode_count) {
        if (call==UOS_SYS_MKDIR) { return persist_mkdir(&data_volume,path); }
        if (call==UOS_SYS_REMOVE) { return persist_remove(&data_volume,path,directory); }
        return persist_rename(&data_volume,path,target);
    }
    if (!v7_writable()) { return v7_failed ? FS_IO : FS_READ_ONLY; }
    struct ourfs_v7_mutation *work=kmalloc(sizeof(*work));
    if (!work) { return FS_NO_MEMORY; }
    enum fs_result r;
    if (call==UOS_SYS_MKDIR) { r=ourfs_v7_mkdir(&v7_volume,work,path); }
    else if (call==UOS_SYS_REMOVE) { r=ourfs_v7_unlink(&v7_volume,work,path,directory); }
    else { r=ourfs_v7_rename(&v7_volume,work,path,target,false); }
    (void)kfree(work);
    if (r==FS_IO || r==FS_CORRUPT) { v7_failed=true; }
    return r;
}

static void release(struct app *p)
{
    if (p->child_pending) { release(p+1); }
    record_release(&file_records,(uintptr_t)p,0);
    rv_hv_owner_close((uintptr_t)p);
    udp_close_owner((uintptr_t)p);
    tcp_close_owner((uintptr_t)p,rv_time()/(timer_frequency()/1000));
    for (unsigned i=0;i<HANDLES;++i) {
        if (p->files[i].buf) { (void)kfree(p->files[i].buf);p->files[i].buf=NULL; }
    }
    for (unsigned i=0;i<USER_SLOTS;++i) {
        if (p->leaf[i]&1) { unmap_slot_page(p,i); }
    }
    memset(p,0,sizeof(*p));
}
static void prepare_tables(struct app *p)
{
    memset(p->root,0,sizeof(p->root));
    memset(p->middle,0,sizeof(p->middle));
    memset(p->leaf,0,sizeof(p->leaf));
    memset(&p->fpu,0,sizeof(p->fpu));
    memset(p->regions,0,sizeof(p->regions));
    memset(p->pi_locks,0,sizeof(p->pi_locks));
    memcpy(p->root,shared_root,RV_PAGE);
    p->root[RV_USER_CODE>>30]=pte((uintptr_t)p->middle)|1;
    p->middle[0]=pte((uintptr_t)p->leaf)|1;
}
static bool prepare(struct app *p)
{
    prepare_tables(p);
    for (unsigned i=STACK_FIRST;i<USER_SLOTS;++i) {
        if (!alloc_slot_page(p,i,USER_R|USER_W)) { release(p);return false; }
    }
    return true;
}
struct elf_module {
    unsigned char *image;
    size_t bytes;
    struct app_image_plan plan;
    struct app_elf_dynamic dynamic;
};
enum { ELF_LIBRARY_LIMIT=8 };
struct elf_link {
    struct app *app;
    struct elf_module application,libraries[ELF_LIBRARY_LIMIT];
    const char *names[ELF_LIBRARY_LIMIT];
    bool visiting[ELF_LIBRARY_LIMIT];
    unsigned count;
    uint64_t next;
};

static bool read_elf(const char *path,struct elf_module *module)
{
    struct fat32_entry entry;
    if (!path || fat32_lookup(&boot,path,&entry)!=FS_OK || entry.directory ||
        !entry.size || entry.size>IMAGE_PAGES*RV_PAGE) { return false; }
    module->image=kmalloc(entry.size);
    if (!module->image) { return false; }
    module->bytes=entry.size;
    size_t got;
    return fat32_read(&boot,&entry,0,module->image,entry.size,&got)==FS_OK && got==entry.size;
}

static bool read_application(struct app *app,const char *name,struct elf_module *module)
{
    if (!data_route(app,name)) { return read_elf(boot_path(app,name),module); }
    char path[RAMFS_PATH_MAX];
    bool directory;
    uint64_t bytes;
    if (!v7_volume.inode_count || v7_failed || !data_path(app,name,path) ||
        ourfs_v7_stat(&v7_volume,path,&directory,&bytes)!=FS_OK ||
        directory || !bytes || bytes>IMAGE_PAGES*RV_PAGE) { return false; }
    module->image=kmalloc((size_t)bytes);
    if (!module->image) { return false; }
    module->bytes=(size_t)bytes;
    size_t got;
    return data_read(path,0,module->image,module->bytes,&got)==FS_OK && got==module->bytes;
}

static bool load_dependencies(struct elf_link *link,const struct elf_module *parent)
{
    for (unsigned i=0;i<parent->dynamic.needed_count;++i) {
        const char *name=app_elf_string(parent->image,&parent->plan,&parent->dynamic,parent->dynamic.needed[i]);
        if (!name || !*name || equals(name,".") || equals(name,"..")) { return false; }
        const char *c=name;
        for (;*c;++c) {
            if (c-name==48) { return false; }
            if (!((*c>='a' && *c<='z') || (*c>='A' && *c<='Z') || (*c>='0' && *c<='9') ||
                  *c=='.' || *c=='_' || *c=='-')) { return false; }
        }
        unsigned index=0;
        while (index<link->count && !equals(link->names[index],name)) { ++index; }
        if (index<link->count) {
            if (link->visiting[index]) { return false; }
            continue;
        }
        if (index==ELF_LIBRARY_LIMIT || link->next>=IMAGE_END) { return false; }
        ++link->count;
        link->names[index]=name;
        link->visiting[index]=true;
        char path[64]="/lib/";
        memcpy(path+5,name,(size_t)(c-name)+1);
        struct elf_module *lib=&link->libraries[index];
        if (!read_elf(path,lib) || app_elf_plan_at(lib->image,lib->bytes,link->next,true,&lib->plan)!=APP_ELF_OK ||
            lib->plan.end>IMAGE_END || !lib->plan.dynamic_bytes ||
            !app_elf_dynamic(lib->image,&lib->plan,&lib->dynamic)) { return false; }
        link->next=(lib->plan.end+RV_PAGE-1)&~(uint64_t)(RV_PAGE-1);
        if (!load_dependencies(link,lib)) { return false; }
        link->visiting[index]=false;
    }
    return true;
}

static bool plan_elf(struct elf_link *link)
{
    struct elf_module *app=&link->application;
    if (app_elf_plan(app->image,app->bytes,&app->plan)!=APP_ELF_OK || app->plan.interpreter_bytes ||
        !app_elf_dynamic(app->image,&app->plan,&app->dynamic)) { return false; }
    uint64_t end=IMAGE_END;
    if (app->dynamic.needed_count) {
        if (!load_dependencies(link,app)) { return false; }
        end=LIB_BASE-RV_PAGE;
    } else if (app->dynamic.plt_bytes) { return false; }
    if (app->plan.end>end) { return false; }
    if (app_elf_pie(app->image,app->bytes)) {
        uint32_t sample;
        unsigned placements=(unsigned)((end-app->plan.end)/RV_PAGE);
        uint64_t bias=RV_USER_CODE;
        if (placements && virtio_rng_read(&sample,sizeof(sample))==BLOCK_OK) {
            bias+=(uint64_t)(1+sample%placements)*RV_PAGE;
        }
        return app_elf_plan_at(app->image,app->bytes,bias,false,&app->plan)==APP_ELF_OK;
    }
    return true;
}

static bool map_elf(struct app *app,const struct elf_module *module,bool library)
{
    for (unsigned i=0;i<module->plan.count;++i) {
        const struct app_segment *s=&module->plan.segments[i];
        unsigned first=(unsigned)((s->vaddr-RV_USER_CODE)/RV_PAGE);
        bool writable=(s->flags&APP_PF_W)!=0;
        for (uint64_t page=0;page<s->memsz;page+=RV_PAGE) {
            unsigned slot=first+(unsigned)(page/RV_PAGE);
            uint64_t *cache=library && !writable ? &library_pages[slot-LIB_FIRST] : NULL;
            if (cache && *cache) {
                uint8_t *refs=user_refs(*cache);
                if (*refs==UINT8_MAX || (app->leaf[slot]&1)) { return false; }
                ++*refs;
                map_page_pa(app,slot,*cache,USER_R);
                continue;
            }
            uint64_t pa=alloc_slot_page(app,slot,USER_R|(writable ? USER_W : 0));
            if (!pa) { return false; }
            if (page<s->filesz) {
                size_t chunk=s->filesz-page<RV_PAGE ? (size_t)(s->filesz-page) : RV_PAGE;
                memcpy((void *)(uintptr_t)pa,module->image+s->offset+page,chunk);
            }
        }
    }
    return true;
}

static bool resolve_elf(void *context,const char *name,uint64_t *value)
{
    const struct elf_link *link=context;
    for (unsigned i=0;i<link->count;++i) {
        const struct elf_module *lib=&link->libraries[i];
        if (app_elf_symbol(lib->image,&lib->plan,&lib->dynamic,name,value)) { return true; }
    }
    return false;
}

static bool store_elf(void *context,uint64_t address,uint64_t value)
{
    struct app *app=((struct elf_link *)context)->app;
    return value<IMAGE_END && check_user_range(app,value,1,USER_R) &&
        copy_to_user(app,address,&value,sizeof(value));
}

static void seal_elf(struct app *app,const struct elf_module *module,bool library)
{
    for (unsigned i=0;i<module->plan.count;++i) {
        const struct app_segment *s=&module->plan.segments[i];
        unsigned first=(unsigned)((s->vaddr-RV_USER_CODE)/RV_PAGE);
        unsigned rights=USER_R|(s->flags&APP_PF_W ? USER_W : 0)|(s->flags&APP_PF_X ? USER_X : 0);
        for (unsigned page=0;page<(s->memsz+RV_PAGE-1)/RV_PAGE;++page) {
            unsigned slot=first+page;
            uint64_t pa=slot_pa(app,slot);
            map_page_pa(app,slot,pa,rights);
            if (library && !(rights&USER_W)) {
                uint64_t *cache=&library_pages[slot-LIB_FIRST];
                if (*cache==pa) {
                    if (rights&USER_X) { ++library_text_reuses; }
                    else { ++library_rodata_reuses; }
                }
                *cache=pa;
            }
        }
    }
}

static bool load(struct app *app,const struct app_args *args)
{
    struct elf_link *link=kmalloc(sizeof(*link));
    if (!link) { return false; }
    memset(link,0,sizeof(*link));link->app=app;link->next=LIB_BASE;
    struct elf_module *exe=&link->application;
    bool ok=read_application(app,args->bytes,exe) && plan_elf(link) && prepare(app) && map_elf(app,exe,false);
    bool cache=link->count==1 && equals(link->names[0],"libuos.so");
    for (unsigned i=0;ok && i<link->count;++i) { ok=map_elf(app,&link->libraries[i],cache); }
    for (unsigned i=0;ok && i<link->count;++i) {
        struct elf_module *lib=&link->libraries[i];
        ok=app_elf_relocate(lib->image,&lib->plan,&lib->dynamic,resolve_elf,store_elf,link);
    }
    ok=ok && app_elf_relocate(exe->image,&exe->plan,&exe->dynamic,resolve_elf,store_elf,link);
    if (ok) {
        seal_elf(app,exe,false);
        for (unsigned i=0;i<link->count;++i) { seal_elf(app,&link->libraries[i],cache); }
        app->entry=exe->plan.entry;
        app->args=*args;
        struct sha256 hash;
        sha256_init(&hash);sha256_update(&hash,exe->image,exe->bytes);sha256_final(&hash,app->image_sha256);
    }
    for (unsigned i=0;i<link->count;++i) {
        if (!kfree(link->libraries[i].image)) { rv_fail("RV64 library staging release"); }
    }
    if (!kfree(exe->image) || !kfree(link)) { rv_fail("RV64 ELF staging release"); }
    return ok;
}
static void set_deadline(uint64_t deadline)
{
    if (rv_sbi(0x54494d45,0,deadline,0,0)) { rv_fail("RV64 user timer"); }
}
static uint64_t address_space(const struct app *app)
{ return (UINT64_C(8)<<60)|((uintptr_t)app->root>>12); }

static void execute(struct app *app,uint64_t deadline,const uint64_t *regs)
{
    unsigned long status;
    __asm__ volatile("csrrci %0,sstatus,2" : "=r"(status) :: "memory");
    unsigned hart=rv_hart();
    struct app *parent=running[hart];
    if (parent) { rv_fp_save(&parent->fpu); }
    app->deadline=deadline;
    running[hart]=app;
    uint64_t slice=rv_time()+PIPE_SLICE_MS*(timer_frequency()/1000);
    set_deadline((app->streaming || hart!=owner_hart || app->deferred) && slice<deadline ? slice : deadline);
    rv_fp_restore(&app->fpu);
    app->user_entered=rv_time();
    app->user_trapped=0;
    rv_enter(app->entry,USER_TOP,address_space(app),0,regs);
    rv_fp_save(&app->fpu);
    running[hart]=parent;
    if (parent) { rv_fp_restore(&parent->fpu);rv_satp(address_space(parent)); }
    set_deadline(parent ? parent->deadline : UINT64_MAX);
    if (status&2) { __asm__ volatile("csrsi sstatus,2" ::: "memory"); }
}

bool rv_runtime_active(void) { return running[rv_hart()]!=NULL; }

static void worker_slice(void *context)
{
    struct app *app=context;
    execute(app,app->deadline,app->resumed ? app->context : NULL);
}

static bool start_worker_slice(struct app *app,uint64_t deadline)
{
    if (!worker_online || app->deferred) { return false; }
    app->deadline=deadline;
    return rv_smp_worker_start(worker_slice,app);
}

static void run_foreground(struct app *app,uint64_t deadline,const uint64_t *regs,bool return_on_record)
{
    if (regs) { memcpy(app->context,regs,sizeof(app->context));app->resumed=true; }
    while (!app->finished) {
        if (app->pipe_wait==PIPE_RECORD_WAIT) {
            if (return_on_record) { break; }
            uint64_t next=rv_time()+timer_frequency()/1000;
            rv_wait_irq(next<app->record_until ? next : app->record_until);
            app->pipe_wait=PIPE_READY;
        }
        if (start_worker_slice(app,deadline)) {
            rv_smp_worker_join();
            ++worker_dispatches;
        } else {
            execute(app,deadline,app->resumed ? app->context : NULL);
        }
    }
}
static unsigned finish(struct app *app,int status)
{
    app->status=status;
    app->finished=true;
    if (app->streaming) {
        tcp_close_owner((uintptr_t)app,rv_time()/(timer_frequency()/1000));
        udp_close_owner((uintptr_t)app);
        ++network_generation;
        app->pipe_wait=PIPE_FINISHED;
        if (app->reader) { app->reader->reader_closed=true; }
        if (app->writer) { app->writer->writer_closed=true; }
    }
    rv_satp(rv_kernel_satp);
    return 1;
}
static int64_t read_line(struct app *app, char *line,size_t capacity)
{
    size_t length=0;
    bool overflow=false;
    for (;;) {
        rv_net_poll();
        if (rv_time()>=app->deadline) { return UOS_EINTR; }
        unsigned char key;
        if (!rv_console_poll(&key)) { continue; }
        if (key=='\n' && skip_lf) { skip_lf=false;continue; }
        skip_lf=key=='\r';
        if (key=='\r' || key=='\n') {
            rv_print("\r\n");
            line[length]=0;
            return overflow ? UOS_ERROR : (int64_t)length;
        }
        if (key==3) { rv_print("^C\r\n");return UOS_ERROR; }
        if (key==4 && !length) { return UOS_EOF; }
        if ((key==8 || key==127) && length && !overflow) { --length;rv_print("\b \b"); }
        if (key>=' ' && key<127 && !overflow) {
            if (length==capacity-1) { overflow=true; }
            else { line[length++]=(char)key;rv_write((const char *)&key,1); }
        }
    }
}

struct listing { unsigned remaining;bool found;struct uos_entry entry; };
static void list_ram(const char *name,bool directory,size_t bytes,void *context)
{
    struct listing *list=context;
    if (list->found || list->remaining--) { return; }
    size_t i=0;
    while (name[i] && i+1<sizeof(list->entry.name)) { list->entry.name[i]=name[i];++i; }
    list->entry.bytes=bytes;
    list->entry.type=directory ? UOS_DIRECTORY : UOS_FILE;
    list->found=true;
}
static bool list_boot(const struct fat32_entry *entry,void *context)
{
    if (!equals(entry->name,".") && !equals(entry->name,"..")) {
        list_ram(entry->alias,entry->directory,entry->size,context);
    }
    return !((const struct listing *)context)->found;
}

static enum fs_result data_stat(const char *path,bool *directory,uint64_t *size)
{
    if (v7_volume.inode_count) { return ourfs_v7_stat(&v7_volume,path,directory,size); }
    enum fs_result r=persist_stat(&data_volume,path,directory);
    *size=0;
    if (r==FS_OK && !*directory) {
        struct listing first={0};
        r=persist_list(&data_volume,path,list_ram,&first);
        *size=first.entry.bytes;
    }
    return r;
}

static int64_t stat_file(struct app *p,const char *path,struct uos_entry *out)
{
    const char *fat=boot_path(p,path);
    struct listing list={0};
    if (data_route(p,path)) {
        char relative[RAMFS_PATH_MAX];
        bool directory;
        uint64_t bytes;
        if (!data_path(p,path,relative) || data_stat(relative,&directory,&bytes)!=FS_OK) { return UOS_ENOENT; }
        if (directory) { list_ram("",true,0,&list); }
        else {
            const char *name=relative;
            for (const char *part=relative;*part;++part) { if (*part=='/') { name=part+1; } }
            list_ram(name,false,(size_t)bytes,&list);
        }
    } else if (fat) {
        if (equals(fat,"/") || equals(fat,".")) { list_ram("boot",true,0,&list); }
        else {
            struct fat32_entry entry;
            if (fat32_lookup(&boot,fat,&entry)!=FS_OK) { return UOS_ENOENT; }
            list_boot(&entry,&list);
        }
    } else {
        int node;
        if (ramfs_lookup(p->cwd<0 ? 0 : p->cwd,path,&node)!=FS_OK) { return UOS_ENOENT; }
        char canonical[RAMFS_PATH_MAX];
        struct fs_metadata meta;
        if (ramfs_node_path(node,canonical,sizeof(canonical))!=FS_OK ||
            ramfs_metadata(canonical,&meta)!=FS_OK) { return UOS_ENOENT; }
        list_ram("",(meta.mode&FS_MODE_TYPE)==FS_MODE_DIR,(size_t)meta.bytes,&list);
    }
    *out=list.entry;
    return 0;
}

/* A v7 descriptor stores its canonical path. Keep that path bound to the
 * same inode until the last descriptor closes, including across fork. */
static bool v7_path_busy(const char *path,bool write,bool subtree)
{
    if (!v7_volume.inode_count) { return false; }
    size_t length=text_length(path);
    if (pipeline_destination && write) {
        size_t n=0;
        while (n<length && pipeline_destination[n]==path[n]) { ++n; }
        if (n==length && (!pipeline_destination[n] || (subtree && (length==1 || pipeline_destination[n]=='/')))) {
            return true;
        }
    }
    for (unsigned i=0;i<DEPTH+UOS_PIPE_STAGES;++i) {
        const struct app *app=i<DEPTH ? &apps[i] : &stages_pool[i-DEPTH];
        for (unsigned j=0;j<HANDLES;++j) {
            const struct file *file=&app->files[j];
            if (!file->live || !file->v7 || (!write && !file->writable)) { continue; }
            size_t n=0;
            while (n<length && file->path[n]==path[n]) { ++n; }
            if (n==length && (!file->path[n] || (subtree && (length==1 || file->path[n]=='/')))) { return true; }
        }
    }
    return false;
}

static int64_t open_file(struct app *app,const char *path,unsigned flags)
{
    if (flags&~(uint64_t)(UOS_READ|UOS_WRITE|UOS_CREATE|UOS_TRUNC|UOS_EXCL|UOS_APPEND|UOS_CLOEXEC)) {
        return UOS_ERROR;
    }
    for (unsigned i=0;i<HANDLES;++i) {
        struct file *file=&app->files[i];
        if (file->live) { continue; }
        const char *fat=boot_path(app,path),*bytes;
        file->data=data_route(app,path);file->fat=false;file->writable=false;file->buf=NULL;
        file->v7=file->data && v7_volume.inode_count;
        file->capacity=0;file->flags=flags;
        if (flags&UOS_WRITE) {
            if (!file->data || !data_writable()) { return UOS_EACCES; }
            if (!data_path(app,path,file->path)) { return UOS_ENOENT; }
            bool directory=false;
            uint64_t bytes;
            enum fs_result st=data_stat(file->path,&directory,&bytes);
            if (st==FS_OK && directory) { return UOS_ERROR; }
            if (st==FS_OK && (flags&UOS_EXCL)) { return UOS_EEXIST; }
            if (st==FS_NOT_FOUND && !(flags&UOS_CREATE)) { return UOS_ENOENT; }
            if (st!=FS_OK && st!=FS_NOT_FOUND) { return data_error(st); }
            if (file->v7) {
                if (v7_path_busy(file->path,true,false)) { return UOS_EBUSY; }
                if (st==FS_NOT_FOUND || (flags&UOS_TRUNC)) {
                    st=v7_replace(file->path,0,0,NULL,0,false);
                    if (st!=FS_OK) { return data_error(st); }
                    bytes=0;
                }
                file->size=bytes;file->offset=0;file->writable=true;file->live=true;
                return (int64_t)(i+1);
            }
            file->buf=kmalloc(DATA_V5_FILE_BYTES);
            if (!file->buf) { return UOS_ENOMEM; }
            file->capacity=DATA_V5_FILE_BYTES;file->size=0;
            if (st==FS_OK && !(flags&UOS_TRUNC)) {
                enum fs_result rd=persist_read(&data_volume,file->path,0,file->buf,file->capacity,&file->size);
                if (rd!=FS_OK) { (void)kfree(file->buf);file->buf=NULL;return data_error(rd); }
            }
            file->writable=true;file->offset=0;file->live=true;
            return (int64_t)(i+1);
        }
        if (flags!=UOS_READ && flags!=(UOS_READ|UOS_CLOEXEC)) { return UOS_EACCES; }
        if (file->data) {
            bool directory;
            uint64_t bytes;
            if (!data_path(app,path,file->path) || data_stat(file->path,&directory,&bytes)!=FS_OK ||
                directory) { return UOS_ENOENT; }
            if (v7_path_busy(file->path,false,false)) { return UOS_EBUSY; }
            file->size=bytes;
        } else if (fat) {
            if (fat32_lookup(&boot,fat,&file->entry)!=FS_OK || file->entry.directory) { return UOS_ENOENT; }
            file->size=file->entry.size;file->fat=true;
        } else {
            int node;
            if (ramfs_lookup(app->cwd<0 ? 0 : app->cwd,path,&node)!=FS_OK ||
                ramfs_node_path(node,file->path,sizeof(file->path))!=FS_OK ||
                ramfs_read(0,file->path,&bytes,&file->size)!=FS_OK) { return UOS_ENOENT; }
            file->fat=false;
        }
        file->offset=0;file->live=true;
        return (int64_t)(i+1);
    }
    return UOS_ENOSPC;
}

static int64_t close_file(struct app *app,struct file *file)
{
    unsigned inode=file->record_inode;
    if (!inode && file->v7 && ourfs_v7_file_id(&v7_volume,file->path,&inode)!=FS_OK) { inode=0; }
    if (inode) { record_release(&file_records,(uintptr_t)app,inode); }
    int64_t r=0;
    if (file->writable && !file->v7) {
        enum fs_result wr=persist_write(&data_volume,file->path,file->buf ? file->buf : (const void *)"",file->size,false);
        r=wr==FS_OK ? 0 : data_error(wr);
    }
    if (file->buf) { (void)kfree(file->buf);file->buf=NULL; }
    *file=(struct file){0};
    return r;
}

static int64_t file_read(struct file *file,void *out,size_t capacity)
{
    if (!(file->flags&UOS_READ)) { return UOS_EACCES; }
    if (file->offset>=file->size) { return 0; }
    size_t size=file->size-file->offset,count=0;
    if (size>capacity) { size=capacity; }
    if (!size) { return 0; }
    if (file->writable && !file->v7) {
        memcpy(out,file->buf+file->offset,size);count=size;
    } else if (file->data) {
        enum fs_result r=data_read(file->path,file->offset,out,size,&count);
        if (r!=FS_OK) { return data_error(r); }
    } else if (file->fat) {
        if (fat32_read(&boot,&file->entry,(uint32_t)file->offset,out,size,&count)!=FS_OK) { return UOS_ERROR; }
    } else {
        const char *data;
        size_t available;
        if (ramfs_read(0,file->path,&data,&available)!=FS_OK ||
            file->offset>available || size>available-file->offset) { return UOS_ERROR; }
        memcpy(out,data+file->offset,size);count=size;
    }
    file->offset+=count;return (int64_t)count;
}

static int64_t pipe_chain(struct app *,const struct app_args *,unsigned,uint64_t,const struct uos_stdio *,bool);
static int64_t spawn(struct app *p,uint64_t args_va,uint64_t seconds,uint64_t io,uint64_t flags)
{
    struct app_args args;
    if (!copy_from_user(p,&args,args_va,sizeof(args))) { return UOS_EFAULT; }
    if (!app_args_valid(&args) || (flags&~(UOS_SPAWN_TERMINAL_IDLE|UOS_SPAWN_INHERIT_STREAMS|UOS_SPAWN_STDOUT_APPEND)) ||
        !seconds || seconds>UOS_SPAWN_TIMEOUT_MAX || p->child || p->streaming || p==&apps[DEPTH-1]) { return UOS_ERROR; }
    if (io) {
        struct uos_stdio paths;
        if (!copy_from_user(p,&paths,io,sizeof(paths))) { return UOS_EFAULT; }
        int64_t result=pipe_chain(p,&args,1,seconds,&paths,(flags&UOS_SPAWN_STDOUT_APPEND)!=0);
        if (result<0) { return result; }
        p->child_status=(int)result;p->child=next_pid++;
        p->child_fault=(struct uos_child_core){0};
        return (int64_t)p->child;
    }
    struct app *child=p+1;
    child->cwd=p->cwd;
    memcpy(child->data_cwd,p->data_cwd,sizeof(child->data_cwd));
    if (!load(child,&args)) { release(child);return UOS_ENOENT; }
    uint64_t deadline=rv_time()+seconds*timer_frequency();
    run_foreground(child,deadline<p->deadline ? deadline : p->deadline,NULL,false);
    p->child_status=child->status;p->child=next_pid++;
    p->child_fault=child->fault;
    release(child);
    return (int64_t)p->child;
}

static int64_t fork_app(struct app *p,uint64_t *regs)
{
    if (p->child || p->streaming || p==&apps[DEPTH-1]) { return UOS_EBUSY; }
    struct app *child=p+1;
    prepare_tables(child);
    for (unsigned i=0;i<USER_SLOTS;++i) {
        uint64_t entry=p->leaf[i];
        if (!(entry&1)) { continue; }
        uint8_t *refs=user_refs(slot_pa(p,i));
        if (*refs==UINT8_MAX) { release(child);return UOS_ENOMEM; }
        ++*refs;
        bool shared=false;
        uint64_t va=RV_USER_CODE+(uint64_t)i*RV_PAGE;
        for (unsigned r=0;r<RV_REGION_MAX;++r) {
            const struct rv_region *region=&p->regions[r];
            if (region->used && region->shared && va>=region->base &&
                va-region->base<(uint64_t)region->pages*RV_PAGE) { shared=true;break; }
        }
        child->leaf[i]=(!shared && (entry&USER_W)) ? (entry&~(uint64_t)USER_W)|USER_COW : entry;
    }
    rv_fp_save(&p->fpu);
    child->fpu=p->fpu;
    memcpy(child->regions,p->regions,sizeof(child->regions));
    child->args=p->args;child->cwd=p->cwd;
    memcpy(child->image_sha256,p->image_sha256,sizeof(child->image_sha256));
    memcpy(child->data_cwd,p->data_cwd,sizeof(child->data_cwd));
    for (unsigned i=0;i<HANDLES;++i) {
        if (!p->files[i].live) { continue; }
        child->files[i]=p->files[i];
        if (p->files[i].buf) {
            child->files[i].buf=kmalloc(p->files[i].capacity);
            if (child->files[i].buf) { memcpy(child->files[i].buf,p->files[i].buf,p->files[i].size); }
            else { release(child);return UOS_ENOMEM; }
        }
    }
    /* Publish the parent downgrade only after all fallible setup. Entry and
     * return through execute() flush translations on the owning hart. */
    for (unsigned i=0;i<USER_SLOTS;++i) { p->leaf[i]=child->leaf[i]; }
    uint64_t copy[32];
    memcpy(copy,regs,sizeof(copy));copy[RV_A0]=0;
    child->entry=regs[RV_SEPC];
    run_foreground(child,p->deadline,copy,true);
    p->child=next_pid++;
    if (child->finished) { p->child_status=child->status;p->child_fault=child->fault;release(child); }
    else { p->child_pending=true; }
    return (int64_t)p->child;
}

static void resume_record_child(struct app *parent,bool wait)
{
    if (!parent->child_pending) { return; }
    struct app *child=parent+1;
    if (!wait) { child->pipe_wait=PIPE_READY; }
    run_foreground(child,child->deadline,NULL,!wait);
    if (child->finished) {
        parent->child_status=child->status;
        parent->child_fault=child->fault;
        release(child);
        parent->child_pending=false;
    }
}

static bool terminated(const char *path,size_t size)
{
    for (size_t i=0;i<size;++i) { if (!path[i]) { return true; } }
    return false;
}

static bool pipeline_runnable(struct app *p)
{
    switch (p->pipe_wait) {
    case PIPE_FINISHED:return false;
    case PIPE_READ_WAIT:return p->reader->used || p->reader->writer_closed;
    case PIPE_WRITE_WAIT:return p->writer->reader_closed || PIPE_BYTES-p->writer->used>=p->write_needed;
    case PIPE_NET_WAIT:return rv_time()>=p->network_next || p->network_irqs!=rv_net_interrupts() ||
        p->network_generation!=network_generation;
    case PIPE_RECORD_WAIT:return true;
    case PIPE_READY:return true;
    }
    return false;
}

static int64_t flush_pipe_output(struct pipe_output *output)
{
    if (output->error || !output->used) { return output->error; }
    if (output->used>UINT32_MAX-output->offset) { return output->error=UOS_ENOSPC; }
    uint32_t end=output->offset+(uint32_t)output->used;
    enum fs_result r=ourfs_v7_patch_inode(&v7_volume,output->work,output->inode,end,output->offset,
                                         output->buffer,output->used);
    if (r==FS_IO || r==FS_CORRUPT) { v7_failed=true; }
    if (r!=FS_OK) { return output->error=data_error(r); }
    output->offset=end;output->used=0;
    return 0;
}

static int64_t stream_pipe_output(struct pipe_output *output,const char *data,size_t bytes)
{
    if (output->error) { return output->error; }
    for (size_t at=0;at<bytes;) {
        size_t room=sizeof(output->buffer)-output->used;
        size_t n=bytes-at<room ? bytes-at : room;
        memcpy(output->buffer+output->used,data+at,n);
        output->used+=n;at+=n;
        if (output->used==sizeof(output->buffer) && flush_pipe_output(output)) { return output->error; }
    }
    return (int64_t)bytes;
}

static int64_t pipe_chain(struct app *parent,const struct app_args *stages,unsigned count,uint64_t seconds,
                          const struct uos_stdio *io,bool append)
{
    if (!stages) { return UOS_EFAULT; }
    if (pipeline_live || parent->child || !seconds || seconds>UOS_SPAWN_TIMEOUT_MAX) { return UOS_EBUSY; }
    for (unsigned i=0;i<count;++i) { if (!app_args_valid(&stages[i])) { return UOS_ERROR; } }
    if (io && (!terminated(io->input,sizeof(io->input)) || !terminated(io->output,sizeof(io->output)))) {
        return UOS_ERROR;
    }
    char output_path[RAMFS_PATH_MAX],*output=NULL;
    struct pipe_output *staged=NULL;
    size_t prefix=0;
    if (io && io->output[0]) {
        if (!data_route(parent,io->output) || !data_writable() ||
            !data_path(parent,io->output,output_path)) { return UOS_EACCES; }
        if (v7_path_busy(output_path,true,false)) { return UOS_EBUSY; }
        bool directory;
        uint64_t bytes;
        enum fs_result stat=data_stat(output_path,&directory,&bytes);
        if (stat==FS_OK && (!append || directory)) { return UOS_EEXIST; }
        if (stat!=FS_OK && stat!=FS_NOT_FOUND) { return data_error(stat); }
        if (v7_volume.inode_count) {
            if (stat==FS_OK && bytes>UINT32_MAX) { return UOS_ENOSPC; }
            staged=kcalloc(1,sizeof(*staged));
            if (!staged) { return UOS_ENOMEM; }
            staged->work=kmalloc(sizeof(*staged->work));
            uint64_t size;
            enum fs_result r=staged->work ? ourfs_v7_stage_file(&v7_volume,staged->work,output_path,
                                                              append,&staged->inode,&size) : FS_NO_MEMORY;
            if (r==FS_OK) {
                staged->offset=(uint32_t)size;
                while (stat==FS_OK && staged->offset<bytes) {
                    size_t want=bytes-staged->offset<sizeof(staged->buffer) ?
                        (size_t)(bytes-staged->offset) : sizeof(staged->buffer);
                    r=data_read(output_path,staged->offset,staged->buffer,want,&staged->used);
                    if (r!=FS_OK || staged->used!=want) {
                        staged->error=data_error(r==FS_OK ? FS_IO : r);
                        break;
                    }
                    if (flush_pipe_output(staged)) { break; }
                }
                pipeline_destination=output_path;
            }
            else {
                if (r==FS_IO || r==FS_CORRUPT) { v7_failed=true; }
                (void)kfree(staged->work);(void)kfree(staged);
                return data_error(r);
            }
        } else {
            if (stat==FS_OK && bytes>DATA_V5_FILE_BYTES) { return UOS_ENOSPC; }
            output=kmalloc(DATA_V5_FILE_BYTES);
            if (!output) { return UOS_ENOMEM; }
            if (stat==FS_OK) {
                enum fs_result read=data_read(output_path,0,output,DATA_V5_FILE_BYTES,&prefix);
                if (read!=FS_OK) { (void)kfree(output);return data_error(read); }
            }
        }
    }
    pipeline_live=true;
    memset(rings,0,sizeof(rings));
    int64_t status=staged ? staged->error : 0;
    unsigned ready=0;
    while (!status && ready<count) {
        struct app *child=&stages_pool[ready];
        child->cwd=parent->cwd;
        memcpy(child->data_cwd,parent->data_cwd,sizeof(child->data_cwd));
        if (!load(child,&stages[ready])) { status=UOS_ENOENT;release(child);break; }
        child->streaming=true;
        child->reader=ready ? &rings[ready-1] : NULL;
        child->writer=ready+1<count ? &rings[ready] : NULL;
        ++ready;
    }
    if (!status && io && io->input[0]) {
        int64_t file=open_file(&stages_pool[0],io->input,UOS_READ);
        if (file<0) { status=file; }
        else { stages_pool[0].input_file=(unsigned)file; }
    }
    struct app *last=&stages_pool[count-1];
    last->output=output;last->output_size=prefix;last->staged_output=staged;
    if (!status) {
        uint64_t deadline=rv_time()+seconds*timer_frequency();
        if (deadline>parent->deadline) { deadline=parent->deadline; }
        unsigned finished=0;
        unsigned cursor=0;
        while (finished<count && !status) {
            bool progress=false;
            struct app *remote=NULL;
            struct app *local=NULL;
            if (count>1 && rv_time()<deadline) {
                for (unsigned step=0;step<count;++step) {
                    unsigned i=(cursor+step)%count;
                    struct app *candidate=&stages_pool[i];
                    if (!pipeline_runnable(candidate) || !start_worker_slice(candidate,deadline)) { continue; }
                    remote=candidate;cursor=(i+1)%count;progress=true;
                    break;
                }
            }
            for (unsigned i=0;i<count;++i) {
                struct app *child=&stages_pool[i];
                if (child==remote) { continue; }
                if (rv_time()>=deadline) { status=124;break; }
                if (!pipeline_runnable(child)) { continue; }
                progress=true;child->pipe_wait=PIPE_READY;
                execute(child,deadline,child->resumed ? child->context : NULL);
                if (!local) { local=child; }
                if (child->pipe_wait==PIPE_FINISHED) {
                    ++finished;
                    if (child->output_full) { status=UOS_ENOSPC;break; }
                    if (child->status==124 || child->status==125) { status=child->status;break; }
                }
            }
            if (remote) {
                rv_smp_worker_join();
                if (local && local->user_trapped>remote->user_entered &&
                    remote->user_trapped>local->user_entered) { ++pipeline_overlaps; }
            }
            if (!progress && !status) {
                bool waiting=false;
                uint64_t wake=deadline;
                for (unsigned i=0;i<count;++i) {
                    struct app *child=&stages_pool[i];
                    if (child->pipe_wait!=PIPE_NET_WAIT) { continue; }
                    waiting=true;
                    if (pipeline_runnable(child)) { wake=rv_time();break; }
                    if (child->network_next<wake) { wake=child->network_next; }
                }
                if (!waiting) { status=UOS_ERROR; }
                else if (wake>rv_time()) { ++network_parks;rv_wait_irq(wake); }
            }
        }
        if (!status) {
            for (unsigned i=0;i<count;++i) {
                if (stages_pool[i].status) { status=stages_pool[i].status; }
            }
        }
        if (!status && output) {
            status=v7_path_busy(output_path,true,false) ? UOS_EBUSY :
                data_error(data_replace(output_path,output,last->output_size));
        }
    }
    for (unsigned i=0;i<ready;++i) { release(&stages_pool[i]); }
    if (ready<count) { last->output=NULL;last->output_size=0; }
    if (output && !kfree(output)) { rv_fail("RV64 redirection buffer release"); }
    pipeline_destination=NULL;
    if (staged) {
        last->staged_output=NULL;
        if (!status) { status=flush_pipe_output(staged); }
        if (!status && v7_path_busy(output_path,true,false)) { status=UOS_EBUSY; }
        if (!status) {
            enum fs_result r=ourfs_v7_publish_file(&v7_volume,staged->work,output_path,staged->inode,append);
            if (r==FS_IO || r==FS_CORRUPT) { v7_failed=true; }
            status=data_error(r);
        }
        if (!v7_failed) {
            enum fs_result r=ourfs_v7_reap(&v7_volume,staged->work,staged->inode);
            if (r!=FS_OK) {
                v7_failed=true;
                if (!status) { status=data_error(r); }
            }
        }
        (void)kfree(staged->work);(void)kfree(staged);
    }
    pipeline_live=false;
    return status;
}

static int64_t pipeline_syscall(struct app *p,const uint64_t *regs,bool chain)
{
    uint64_t first=regs[RV_A0],count=chain ? regs[RV_A1] : 2,io=regs[RV_A3];
    uint64_t flags=chain ? regs[RV_A3+1] : regs[RV_A7]==UOS_SYS_PIPE_APPEND ? UOS_PIPE_APPEND : 0;
    if (count<2 || count>UOS_PIPE_STAGES || (flags&~(uint64_t)UOS_PIPE_APPEND)) { return UOS_ERROR; }
    struct uos_stdio paths;
    if (io && !copy_from_user(p,&paths,io,sizeof(paths))) { return UOS_EFAULT; }
    if (first%_Alignof(struct app_args)) { return UOS_EFAULT; }
    struct app_args stages[UOS_PIPE_STAGES];
    if (chain) {
        if (!copy_from_user(p,stages,first,count*sizeof(struct app_args))) { return UOS_EFAULT; }
        return pipe_chain(p,stages,(unsigned)count,regs[RV_A2],io ? &paths : NULL,(flags&UOS_PIPE_APPEND)!=0);
    }
    uint64_t second=regs[RV_A1];
    if (second%_Alignof(struct app_args)) { return UOS_EFAULT; }
    if (!copy_from_user(p,&stages[0],first,sizeof(stages[0])) ||
        !copy_from_user(p,&stages[1],second,sizeof(stages[1]))) { return UOS_EFAULT; }
    return pipe_chain(p,stages,2,regs[RV_A2],io ? &paths : NULL,(flags&UOS_PIPE_APPEND)!=0);
}

static int64_t pipe_write(struct app *p,const char *data,size_t bytes)
{
    struct rv_pipe *pipe=p->writer;
    if (pipe->reader_closed) { return UOS_EPIPE; }
    if (bytes>PIPE_BYTES-pipe->used) {
        p->write_needed=bytes;p->pipe_wait=PIPE_WRITE_WAIT;return UOS_EAGAIN;
    }
    unsigned at=(pipe->head+pipe->used)%PIPE_BYTES;
    size_t first=bytes<PIPE_BYTES-at ? bytes : PIPE_BYTES-at;
    memcpy(pipe->bytes+at,data,first);
    if (bytes>first) { memcpy(pipe->bytes,data+first,bytes-first); }
    pipe->used+=(unsigned)bytes;
    ++network_generation;
    return (int64_t)bytes;
}

static int64_t pipe_read(struct app *p,char *out,size_t bytes)
{
    struct rv_pipe *pipe=p->reader;
    if (!pipe->used) {
        if (pipe->writer_closed) { return 0; }
        p->pipe_wait=PIPE_READ_WAIT;return UOS_EAGAIN;
    }
    if (bytes>pipe->used) { bytes=pipe->used; }
    size_t first=bytes<PIPE_BYTES-pipe->head ? bytes : PIPE_BYTES-pipe->head;
    memcpy(out,pipe->bytes+pipe->head,first);
    if (bytes>first) { memcpy(out+first,pipe->bytes,bytes-first); }
    pipe->head=(pipe->head+(unsigned)bytes)%PIPE_BYTES;
    pipe->used-=(unsigned)bytes;
    ++network_generation;
    return (int64_t)bytes;
}

static struct rv_region *rv_find_region(struct app *app,uint64_t base,uint32_t pages)
{
    for (unsigned i=0;i<RV_REGION_MAX;++i) {
        if (app->regions[i].used && app->regions[i].base==base &&
            (!pages || app->regions[i].pages==pages)) { return &app->regions[i]; }
    }
    return NULL;
}

static int64_t rv_vm_map(struct app *app,uint64_t req_va,uint64_t bytes,uint64_t prot,uint64_t flags)
{
    if (!bytes || (bytes%RV_PAGE) || bytes>(uint64_t)(MMAP_END-MMAP_FIRST)*RV_PAGE) { return UOS_ERROR; }
    bool jit=(flags&UOS_MAP_JIT)!=0;
    if (((prot&UOS_WRITE) && (prot&UOS_PROT_EXEC)) || (prot&UOS_PROT_EXEC)) { return UOS_EACCES; }
    if ((prot&~(uint64_t)(UOS_READ|UOS_WRITE|UOS_PROT_EXEC)) || !(flags&UOS_MAP_ANON) ||
        (flags&~(uint64_t)(UOS_MAP_PRIVATE|UOS_MAP_SHARED|UOS_MAP_ANON|UOS_MAP_JIT)) ||
        ((flags&UOS_MAP_PRIVATE) && (flags&UOS_MAP_SHARED)) ||
        (jit && ((flags&(UOS_MAP_PRIVATE|UOS_MAP_ANON|UOS_MAP_JIT))!=(UOS_MAP_PRIVATE|UOS_MAP_ANON|UOS_MAP_JIT) ||
                 (flags&UOS_MAP_SHARED) || prot!=(UOS_READ|UOS_WRITE) || bytes>(uint64_t)JIT_MAX_PAGES*RV_PAGE))) {
        return UOS_ERROR;
    }
    struct rv_region *reg=NULL;
    for (unsigned i=0;i<RV_REGION_MAX;++i) { if (!app->regions[i].used) { reg=&app->regions[i];break; } }
    if (!reg) { return UOS_ENOSPC; }
    unsigned pages=(unsigned)(bytes/RV_PAGE),first=0;
    if (req_va) {
        if (req_va%RV_PAGE || req_va<RV_USER_CODE+(uint64_t)MMAP_FIRST*RV_PAGE) { return UOS_ERROR; }
        uint64_t slot64=(req_va-RV_USER_CODE)/RV_PAGE;
        if (slot64>=MMAP_END || pages>MMAP_END-(unsigned)slot64) { return UOS_ERROR; }
        first=(unsigned)slot64;
        for (unsigned i=0;i<pages;++i) { if (app->leaf[first+i]&1) { return UOS_ENOMEM; } }
    } else {
        unsigned run=0;
        for (unsigned s=MMAP_FIRST;s<MMAP_END;++s) {
            run=(app->leaf[s]&1) ? 0 : run+1;
            if (run==pages) { first=s-pages+1;break; }
        }
        if (!first) { return UOS_ENOMEM; }
    }
    unsigned pte_flags=(prot&UOS_READ ? USER_R : 0)|(prot&UOS_WRITE ? USER_W : 0);
    for (unsigned i=0;i<pages;++i) {
        if (!alloc_slot_page(app,first+i,pte_flags)) {
            for (unsigned j=0;j<i;++j) { unmap_slot_page(app,first+j); }
            return UOS_ENOMEM;
        }
    }
    uint64_t va=RV_USER_CODE+(uint64_t)first*RV_PAGE;
    *reg=(struct rv_region){.base=va,.pages=pages,.rights=(uint8_t)prot,.used=true,.jit=jit,.shared=(flags&UOS_MAP_SHARED)!=0};
    rv_satp(address_space(app));
    return (int64_t)va;
}

static int64_t rv_vm_unmap(struct app *app,uint64_t base,uint64_t bytes,bool exact_zero)
{
    if (!base || (base%RV_PAGE) || (!exact_zero && (!bytes || (bytes%RV_PAGE)))) { return UOS_ERROR; }
    uint32_t expected=exact_zero ? 0 : (uint32_t)(bytes/RV_PAGE);
    struct rv_region *reg=rv_find_region(app,base,expected);
    if (!reg) { return UOS_ERROR; }
    unsigned first=(unsigned)((reg->base-RV_USER_CODE)/RV_PAGE);
    for (unsigned i=0;i<reg->pages;++i) { unmap_slot_page(app,first+i); }
    *reg=(struct rv_region){0};
    rv_satp(address_space(app));
    return 0;
}

static int64_t rv_vm_resize(struct app *app,uint64_t base,uint64_t new_pages)
{
    if (!base || (base%RV_PAGE) || !new_pages || new_pages>16) { return UOS_ERROR; }
    struct rv_region *reg=rv_find_region(app,base,0);
    if (!reg || reg->jit || reg->file || (reg->rights&UOS_PROT_EXEC)) { return UOS_ERROR; }
    if (new_pages==reg->pages) { return 0; }
    unsigned first=(unsigned)((reg->base-RV_USER_CODE)/RV_PAGE);
    if (new_pages<reg->pages) {
        for (unsigned i=(unsigned)new_pages;i<reg->pages;++i) { unmap_slot_page(app,first+i); }
        reg->pages=(uint32_t)new_pages;
        rv_satp(address_space(app));
        return 0;
    }
    if (first+(unsigned)new_pages>MMAP_END) { return UOS_ENOMEM; }
    for (unsigned i=reg->pages;i<new_pages;++i) { if (app->leaf[first+i]&1) { return UOS_ENOMEM; } }
    unsigned pte_flags=(reg->rights&UOS_READ ? USER_R : 0)|(reg->rights&UOS_WRITE ? USER_W : 0);
    for (unsigned i=reg->pages;i<new_pages;++i) {
        if (!alloc_slot_page(app,first+i,pte_flags)) {
            for (unsigned j=reg->pages;j<i;++j) { unmap_slot_page(app,first+j); }
            return UOS_ENOMEM;
        }
    }
    reg->pages=(uint32_t)new_pages;
    rv_satp(address_space(app));
    return 0;
}

static int64_t rv_vm_protect(struct app *app,uint64_t base,uint64_t bytes,uint64_t prot)
{
    if (base<RV_USER_CODE || base>=USER_TOP || base%RV_PAGE || !bytes ||
        bytes%RV_PAGE || bytes>USER_TOP-base) { return UOS_ERROR; }
    if ((prot&UOS_WRITE) && (prot&UOS_PROT_EXEC)) { return UOS_EACCES; }
    if (prot&~(uint64_t)(UOS_READ|UOS_WRITE|UOS_PROT_EXEC)) { return UOS_ERROR; }
    unsigned pages=(unsigned)(bytes/RV_PAGE);
    struct rv_region *reg=rv_find_region(app,base,pages);
    if (!reg) {
        for (unsigned i=0;i<RV_REGION_MAX;++i) {
            struct rv_region *r=&app->regions[i];
            if (!r->used || r->jit) { continue; }
            if (base>=r->base && base+bytes<=r->base+(uint64_t)r->pages*RV_PAGE) { reg=r;break; }
        }
    }
    if (!reg) { return prot==(UOS_READ|UOS_PROT_EXEC) ? UOS_EACCES : UOS_ERROR; }
    if (reg->file && (prot&UOS_WRITE)) { return UOS_EACCES; }
    if (prot==(UOS_READ|UOS_PROT_EXEC)) {
        if (!reg->jit || reg->base!=base || reg->pages!=pages || reg->rights!=(UOS_READ|UOS_WRITE)) {
            return UOS_EACCES;
        }
    } else if (reg->jit || (prot&UOS_PROT_EXEC)) { return UOS_EACCES; }
    unsigned first=(unsigned)((base-RV_USER_CODE)/RV_PAGE);
    unsigned pte_flags=(prot&UOS_READ ? USER_R : 0)|(prot&UOS_WRITE ? USER_W : 0)|(prot&UOS_PROT_EXEC ? USER_X : 0);
    for (unsigned i=0;i<pages;++i) {
        if (!(app->leaf[first+i]&1)) { return reg->jit ? UOS_EFAULT : UOS_ERROR; }
    }
    for (unsigned i=0;i<pages;++i) {
        uint64_t physical=slot_pa(app,first+i);
        unsigned flags=pte_flags;
        if (!reg->shared && (flags&USER_W) && *user_refs(physical)>1) { flags=(flags&~USER_W)|USER_COW; }
        map_page_pa(app,first+i,physical,flags);
    }
    reg->rights=(uint8_t)prot;
    rv_satp(address_space(app)); /* Executes sfence.vma and fence.i */
    return 0;
}

static int64_t rv_pi_call(struct app *p,uint64_t addr,uint64_t val,bool wake)
{
    if (val!=UOS_FUTEX_PI) { return UOS_ERROR; }
    if (addr%sizeof(uint32_t) || !check_user_range(p,addr,sizeof(uint32_t),USER_R|USER_W)) { return UOS_EFAULT; }
    int found=-1,empty=-1;
    for (unsigned i=0;i<RV_PI_MAX;++i) {
        if (p->pi_locks[i]==addr) { found=(int)i;break; }
        if (!p->pi_locks[i] && empty<0) { empty=(int)i; }
    }
    if (wake) {
        if (found<0) { return UOS_EACCES; }
        p->pi_locks[found]=0;
        return 0;
    }
    if (found>=0) { return UOS_EDEADLK; }
    if (empty<0) { return UOS_ENOSPC; }
    p->pi_locks[empty]=addr;
    return 0;
}

static int64_t tcp_io(struct app *p,uint64_t call,uint64_t token,uint64_t address,uint64_t size)
{
    uintptr_t owner=(uintptr_t)p;
    if (call==UOS_SYS_TCP_STATUS) { return tcp_status(owner,token); }
    ++network_generation;
    if (call==UOS_SYS_TCP_SHUTDOWN) { return tcp_shutdown_write(owner,token); }
    if (call==UOS_SYS_TCP_CLOSE) { return tcp_close(owner,token,rv_time()/(timer_frequency()/1000)); }
    if (size>UOS_TCP_MAX_BYTES) { return UOS_EMSGSIZE; }
    char bytes[UOS_TCP_MAX_BYTES];
    if (call==UOS_SYS_TCP_WRITE) {
        if (size && !copy_from_user(p,bytes,address,(size_t)size)) { return UOS_EFAULT; }
        return tcp_write(owner,token,bytes,(size_t)size);
    }
    int64_t ready=size ? prepare_user_write(p,address,(size_t)size) : 0;
    if (ready<0) { return ready; }
    int64_t received=tcp_read(owner,token,bytes,(size_t)size);
    return received<=0 || copy_to_user(p,address,bytes,(size_t)received) ? received : UOS_EFAULT;
}

static uint64_t *tcp_fd(struct app *p,uint64_t fd)
{
    return fd>=RV_TCP_FD_FIRST && fd<UOS_NUMBERED_FD_MAX ? &p->tcp_fds[fd-RV_TCP_FD_FIRST] : NULL;
}

static unsigned numbered_file(struct app *p,uint64_t fd)
{
    if (fd<RV_TCP_FD_FIRST || fd>=UOS_NUMBERED_FD_MAX) { return 0; }
    for (unsigned i=0;i<HANDLES;++i) {
        if (p->files[i].live && p->files[i].numbered==fd) { return i+1; }
    }
    return 0;
}

static int64_t rv_vm_map_file(struct app *p,uint64_t base,uint64_t bytes,uint64_t prot,uint64_t flags,
                              uint64_t handle,uint64_t offset)
{
    if (!bytes || bytes>16*RV_PAGE || offset%RV_PAGE || offset>UINT32_MAX ||
        prot!=UOS_READ || (flags&~(uint64_t)UOS_MAP_NUMBERED)!=UOS_MAP_PRIVATE) { return UOS_ERROR; }
    if (flags&UOS_MAP_NUMBERED) { handle=numbered_file(p,handle); }
    if (!handle || handle>HANDLES || !p->files[handle-1].live) { return UOS_EBADF; }
    struct file file=p->files[handle-1];
    if (!(file.flags&UOS_READ)) { return UOS_EACCES; }
    if (offset>=file.size || bytes>file.size-offset) { return UOS_ERROR; }
    uint64_t length=(bytes+RV_PAGE-1)&~(uint64_t)(RV_PAGE-1);
    file.offset=(size_t)offset;
    int64_t address=rv_vm_map(p,base,length,UOS_READ,UOS_MAP_ANON|UOS_MAP_PRIVATE);
    if (address<0) { return address; }
    unsigned first=(unsigned)(((uint64_t)address-RV_USER_CODE)/RV_PAGE);
    for (unsigned i=0;bytes;++i) {
        size_t wanted=bytes<RV_PAGE ? (size_t)bytes : RV_PAGE;
        int64_t got=file_read(&file,(void *)(uintptr_t)slot_pa(p,first+i),wanted);
        if (got!=(int64_t)wanted) {
            (void)rv_vm_unmap(p,(uint64_t)address,length,false);
            return got<0 ? got : data_error(FS_IO);
        }
        bytes-=wanted;
    }
    rv_find_region(p,(uint64_t)address,0)->file=true;
    return address;
}

static unsigned free_numbered_slot(struct app *p)
{
    for (unsigned fd=RV_TCP_FD_FIRST;fd<UOS_NUMBERED_FD_MAX;++fd) {
        if (!*tcp_fd(p,fd) && !numbered_file(p,fd)) { return fd; }
    }
    return 0;
}

static int64_t record_call(struct app *p,unsigned handle,uint64_t address)
{
    struct uos_file_lock request;
    if (!copy_from_user(p,&request,address,sizeof(request))) { return UOS_EFAULT; }
    int64_t result;
    if (p->record_interrupted) { result=UOS_EINTR; }
    else if (p->record_until && rv_time()>=p->record_until) { result=UOS_ETIMEDOUT; }
    else { result=record_apply(&file_records,(uintptr_t)p,p->files[handle-1].record_inode,&request); }
    if (result==UOS_EAGAIN && request.timeout_ms) {
        if (!p->record_until) { p->record_until=rv_time()+request.timeout_ms*(timer_frequency()/1000); }
        p->pipe_wait=PIPE_RECORD_WAIT;
        return result;
    }
    p->record_until=0;p->record_interrupted=false;
    return result;
}

static int64_t tcp_acquire(struct app *p,uint64_t call,uint64_t arg,bool numbered)
{
    unsigned fd=numbered ? free_numbered_slot(p) : 0;
    if (numbered && !fd) { return UOS_ENOSPC; }
    int64_t token;
    uintptr_t owner=(uintptr_t)p;
    if (call==UOS_SYS_TCP_OPEN) {
        struct uos_tcp_peer peer;
        if (!copy_from_user(p,&peer,arg,sizeof(peer))) { return UOS_EFAULT; }
        token=tcp_open(owner,&peer,rv_time()/(timer_frequency()/1000));
    } else if (call==UOS_SYS_TCP_LISTEN) {
        if (!arg || arg>UINT16_MAX) { return UOS_ERROR; }
        token=tcp_listen(owner,(uint16_t)arg);
    } else {
        if (numbered) {
            uint64_t *listener=tcp_fd(p,arg);
            if (!listener || !*listener) { return UOS_EBADF; }
            arg=*listener;
        }
        token=tcp_accept(owner,arg);
    }
    if (token>=0) { ++network_generation; }
    if (!numbered || token<0) { return token; }
    *tcp_fd(p,fd)=(uint64_t)token;
    return fd;
}

static unsigned tcp_events(struct app *p,uint64_t token,unsigned interest)
{
    unsigned mask=interest|UOS_EVENT_HANGUP|UOS_EVENT_ERROR;
    if (interest&UOS_EVENT_WRITE) { mask|=UOS_EVENT_WRITE_CLOSED; }
    return tcp_ready((uintptr_t)p,token)&mask;
}

static unsigned descriptor_events(struct app *p,uint64_t fd,uint64_t token,unsigned interest)
{
    unsigned handle=numbered_file(p,fd);
    if (handle) {
        unsigned flags=p->files[handle-1].flags;
        return interest&((flags&UOS_READ ? UOS_EVENT_READ : 0)|(flags&UOS_WRITE ? UOS_EVENT_WRITE : 0));
    }
    if (fd<3 && (p->closed_streams&(1u<<(unsigned)fd))) { return UOS_EVENT_ERROR; }
    if (!fd && p->streaming) {
        if (p->input_file) { return interest&UOS_EVENT_READ; }
        if (p->reader) {
            unsigned ready=p->reader->used || p->reader->writer_closed ? UOS_EVENT_READ : 0;
            return (ready&interest)|(p->reader->writer_closed ? UOS_EVENT_HANGUP : 0);
        }
    }
    if (fd==1 && p->writer) {
        if (p->writer->reader_closed) { return UOS_EVENT_HANGUP|UOS_EVENT_ERROR; }
        return p->writer->used<PIPE_BYTES ? interest&UOS_EVENT_WRITE : 0;
    }
    if (fd==1 || fd==2) { return interest&UOS_EVENT_WRITE; }
    return token ? tcp_events(p,token,interest) : UOS_EVENT_ERROR;
}

static int64_t network_wait(struct app *p,uint64_t address,uint64_t count,uint64_t ms,uint64_t flags)
{
    bool poll=flags==UOS_EVENT_POLL;
    if ((!poll && flags) || !count || count>(poll ? UOS_NUMBERED_FD_MAX : UOS_EVENT_MAX) ||
        ms>UOS_WAIT_MAX_MS) { return UOS_ERROR; }
    union {
        struct uos_event events[UOS_EVENT_MAX];
        struct uos_poll_fd fds[UOS_NUMBERED_FD_MAX];
    } input;
    uint64_t tokens[UOS_NUMBERED_FD_MAX];
    size_t bytes=count*(poll ? sizeof(input.fds[0]) : sizeof(input.events[0]));
    int64_t writable=prepare_user_write(p,address,bytes);
    if (writable<0) { return writable; }
    if (!copy_from_user(p,&input,address,bytes)) { return UOS_EFAULT; }
    for (unsigned i=0;i<count;++i) {
        if (poll) {
            struct uos_poll_fd *row=&input.fds[i];
            if (row->flags || row->reserved || row->cursor ||
                (row->events&~(UOS_EVENT_READ|UOS_EVENT_WRITE|UOS_EVENT_FIN_ACK))) { return UOS_ERROR; }
            uint64_t *token=row->fd>=0 ? tcp_fd(p,(unsigned)row->fd) : NULL;
            tokens[i]=token ? *token : 0;
        } else {
            struct uos_event *row=&input.events[i];
            if (!row->events || (row->events&~(UOS_EVENT_READ|UOS_EVENT_WRITE|UOS_EVENT_FIN_ACK))) { return UOS_ERROR; }
            if (row->source==UOS_EVENT_TCP) { tokens[i]=row->object; }
            else if (row->source==UOS_EVENT_FD) {
                uint64_t *token=tcp_fd(p,row->object);
                tokens[i]=token ? *token : 0;
            } else { return UOS_ERROR; }
        }
    }
    uint64_t deadline=p->network_until ? p->network_until : rv_time()+ms*(timer_frequency()/1000);
    for (;;) {
        unsigned irqs=rv_net_interrupts();
        rv_net_poll();
        unsigned ready=0;
        for (unsigned i=0;i<count;++i) {
            if (poll) {
                struct uos_poll_fd *row=&input.fds[i];
                row->revents=row->fd<0 ? 0 : (uint16_t)descriptor_events(p,(unsigned)row->fd,tokens[i],row->events);
                ready+=row->revents!=0;
            } else {
                struct uos_event *row=&input.events[i];
                row->revents=(uint16_t)(row->source==UOS_EVENT_FD ?
                    descriptor_events(p,row->object,tokens[i],row->events) : tcp_events(p,tokens[i],row->events));
                ready+=row->revents!=0;
            }
        }
        uint64_t now=rv_time();
        if (ready || now>=deadline) {
            p->network_until=0;
            return copy_to_user(p,address,&input,bytes) ? (int64_t)ready : UOS_EFAULT;
        }
        if (now>=p->deadline) { p->network_until=0;return UOS_EINTR; }
        uint64_t next=rv_net_deadline();
        if (deadline<next) { next=deadline; }
        if (p->deadline<next) { next=p->deadline; }
        if (p->streaming) {
            p->network_until=deadline;p->network_next=next;p->network_irqs=irqs;
            p->network_generation=network_generation;p->pipe_wait=PIPE_NET_WAIT;
            return UOS_EAGAIN;
        }
        if (next>now) { ++network_parks;rv_wait_irq(next);set_deadline(p->deadline); }
    }
}

static int64_t syscall(struct app *p,uint64_t *regs)
{
    uint64_t a=regs[RV_A0],b=regs[RV_A1],c=regs[RV_A2],d=regs[RV_A3],call=regs[RV_A7];
    char path[RAMFS_PATH_MAX];
    switch (call) {
    case UOS_SYS_WRITE: {
        if (p->closed_streams&(1u<<1)) { return UOS_EBADF; }
        char text[4096];
        if (b>sizeof(text)) { return UOS_EFAULT; }
        if (!b) { return 0; }
        if (!copy_from_user(p,text,a,(size_t)b)) { return UOS_EFAULT; }
        if (p->writer) { return pipe_write(p,text,(size_t)b); }
        if (p->staged_output) { return stream_pipe_output(p->staged_output,text,(size_t)b); }
        if (p->output) {
            if (b>DATA_V5_FILE_BYTES-p->output_size) { p->output_full=true;return UOS_ENOSPC; }
            memcpy(p->output+p->output_size,text,(size_t)b);
            p->output_size+=(size_t)b;return (int64_t)b;
        }
        rv_write(text,(size_t)b);return (int64_t)b;
    }
    case UOS_SYS_STDIN: {
        if (p->closed_streams&1u) { return UOS_EBADF; }
        if (b>512) { return UOS_ERROR; }
        if ((!p->reader && !p->input_file) || !b) { return 0; }
        char out[512];
        int64_t got=p->reader ? pipe_read(p,out,(size_t)b) : file_read(&p->files[p->input_file-1],out,(size_t)b);
        if (got>0 && !copy_to_user(p,a,out,(size_t)got)) { return UOS_EFAULT; }
        if (got==0 && !check_user_range(p,a,(size_t)b,USER_W)) { return UOS_EFAULT; }
        return got;
    }
    case UOS_SYS_PIPE_RUN:case UOS_SYS_PIPE_APPEND:return pipeline_syscall(p,regs,false);
    case UOS_SYS_PIPE_CHAIN:return pipeline_syscall(p,regs,true);
    case UOS_SYS_UDP_OPEN: {
        struct uos_udp_peer peer;
        if (!copy_from_user(p,&peer,a,sizeof(peer))) { return UOS_EFAULT; }
        return udp_open((uintptr_t)p,&peer);
    }
    case UOS_SYS_UDP_SEND: {
        if (c>UOS_UDP_MAX_BYTES) { return UOS_EMSGSIZE; }
        uint8_t buf[UOS_UDP_MAX_BYTES];
        if (c && !copy_from_user(p,buf,b,(size_t)c)) { return UOS_EFAULT; }
        int64_t bytes=udp_send((uintptr_t)p,a,c ? buf : NULL,(size_t)c,rv_time()/(timer_frequency()/1000));
        if (bytes>=0) { rv_net_poll(); }
        return bytes;
    }
    case UOS_SYS_UDP_RECV: {
        if (c>UOS_UDP_MAX_BYTES || d>UOS_UDP_MAX_WAIT_MS) { return UOS_ERROR; }
        uint8_t buf[UOS_UDP_MAX_BYTES];
        uint64_t end=rv_time()+d*(timer_frequency()/1000);
        if (end>p->deadline) { end=p->deadline; }
        for (;;) {
            rv_net_poll();
            int64_t bytes=udp_recv((uintptr_t)p,a,c ? buf : NULL,(size_t)c);
            if (bytes>=0) {
                if (bytes>0 && !copy_to_user(p,b,buf,(size_t)bytes)) { return UOS_EFAULT; }
                return bytes;
            }
            if (bytes!=UOS_EAGAIN || !d) { return bytes; }
            if (rv_time()>=end) { return UOS_ETIMEDOUT; }
        }
    }
    case UOS_SYS_UDP_CLOSE:return udp_close((uintptr_t)p,a);
    case UOS_SYS_TCP_OPEN:case UOS_SYS_TCP_LISTEN:case UOS_SYS_TCP_ACCEPT:
        rv_net_poll();
        return tcp_acquire(p,call,a,false);
    case UOS_SYS_TCP_STATUS:case UOS_SYS_TCP_READ:case UOS_SYS_TCP_WRITE:case UOS_SYS_TCP_CLOSE:
    case UOS_SYS_TCP_SHUTDOWN:
        rv_net_poll();
        return tcp_io(p,call,a,b,c);
    case UOS_SYS_EVENT_WAIT:return network_wait(p,a,b,c,d);
    case UOS_SYS_RANDOM: {
        uint8_t sample[UOS_RANDOM_MAX];
        if (!b || b>sizeof(sample)) { return UOS_ERROR; }
        int64_t result=prepare_user_write(p,a,(size_t)b);
        if (result<0) { return result; }
        if (virtio_rng_read(sample,(size_t)b)!=BLOCK_OK) { return UOS_ERROR; }
        result=copy_to_user(p,a,sample,(size_t)b) ? 0 : UOS_EFAULT;
        crypto_wipe(sample,sizeof(sample));
        return result;
    }
    case UOS_SYS_UTC_TIME: {
        struct uos_utc_time time={.unix_seconds=rv_utc_seconds()};
        if (!time.unix_seconds) { return UOS_ENOTIME; }
        return copy_to_user(p,a,&time,sizeof(time)) ? 0 : UOS_EFAULT;
    }
    case UOS_SYS_TIME_MS:return (int64_t)(rv_time()/(timer_frequency()/1000));
    case UOS_SYS_TIME_US:return (int64_t)(rv_time()/(timer_frequency()/1000000));
    case UOS_SYS_ARGC:return p->args.count;
    case UOS_SYS_ARG: {
        if (a>=p->args.count) { return UOS_ERROR; }
        const char *arg=p->args.bytes+p->args.offset[a];
        size_t len=0;
        while (arg[len]) { ++len; }
        if (c<=len) { return UOS_EFAULT; }
        return copy_to_user(p,b,arg,len+1) ? (int64_t)len : UOS_EFAULT;
    }
    case UOS_SYS_GETCWD: {
        if (p->cwd==BOOT_CWD) { memcpy(path,"/boot",6); }
        else if (p->cwd==DATA_CWD) {
            memcpy(path,"/data",6);
            if (!equals(p->data_cwd,"/")) { memcpy(path+5,p->data_cwd,text_length(p->data_cwd)+1); }
        }
        else if (ramfs_pwd(p->cwd,path,sizeof(path))!=FS_OK) { return UOS_ERROR; }
        size_t length=0;
        while (path[length]) { ++length; }
        if (b<=length) { return UOS_EFAULT; }
        return copy_to_user(p,a,path,length+1) ? (int64_t)length : UOS_EFAULT;
    }
    case UOS_SYS_READLINE:case UOS_SYS_READLINE_EDIT: {
        char line[512];
        if (p->reader || p->input_file) { return UOS_EOF; }
        if (!b || b>sizeof(line)) { return UOS_EFAULT; }
        int64_t ready=prepare_user_write(p,a,(size_t)b);
        if (ready<0) { return ready; }
        int64_t r=read_line(p,line,(size_t)b);
        if (r>=0 && !copy_to_user(p,a,line,(size_t)r+1)) { return UOS_EFAULT; }
        return r;
    }
    case UOS_SYS_READKEY: {
        if (a>UOS_KEY_TIMEOUT_MAX_MS) { return UOS_ERROR; }
        if (p->reader || p->input_file) { return UOS_EAGAIN; }
        uint64_t end=rv_time()+a*(timer_frequency()/1000);
        if (end>p->deadline) { end=p->deadline; }
        for (;;) {
            rv_net_poll();
            unsigned char key=0;
            if (rv_console_poll(&key)) { return key; }
            if (rv_time()>=p->deadline) { return UOS_EINTR; }
            if (!a) { return UOS_EAGAIN; }
            if (rv_time()>=end) { return UOS_ETIMEDOUT; }
        }
    }
    case UOS_SYS_TERMINAL:
        if (a==UOS_TERMINAL_GET_MODE) { return UOS_TTY_DEFAULT; }
        if (a==UOS_TERMINAL_SET_MODE) { return 0; }
        return UOS_ENOTTY;
    case UOS_SYS_NUMBERED_FD: {
        enum { RV_HV_FD=3 };
        if (a==UOS_NFD_TCP_OPEN || a==UOS_NFD_TCP_LISTEN || a==UOS_NFD_TCP_ACCEPT) {
            rv_net_poll();
            uint64_t operation=a==UOS_NFD_TCP_OPEN ? UOS_SYS_TCP_OPEN :
                a==UOS_NFD_TCP_LISTEN ? UOS_SYS_TCP_LISTEN : UOS_SYS_TCP_ACCEPT;
            return tcp_acquire(p,operation,b,true);
        }
        uint64_t *socket=tcp_fd(p,b);
        if (socket && *socket) {
            rv_net_poll();
            if (a==UOS_NFD_READ || a==UOS_NFD_WRITE || a==UOS_NFD_TCP_SHUTDOWN) {
                uint64_t operation=a==UOS_NFD_READ ? UOS_SYS_TCP_READ :
                    a==UOS_NFD_WRITE ? UOS_SYS_TCP_WRITE : UOS_SYS_TCP_SHUTDOWN;
                return tcp_io(p,operation,*socket,c,d);
            }
            if (a==UOS_NFD_CLOSE) {
                int64_t result=tcp_io(p,UOS_SYS_TCP_CLOSE,*socket,0,0);
                if (!result) { *socket=0; }
                return result;
            }
        }
        if (b<3 && (a==UOS_NFD_READ || a==UOS_NFD_WRITE || a==UOS_NFD_CLOSE) &&
            (p->closed_streams&(1u<<(unsigned)b))) { return UOS_EBADF; }
        if (a==UOS_NFD_CLOSE && b<3 && p->streaming) {
            p->closed_streams|=1u<<(unsigned)b;
            if (!b && p->reader) { p->reader->reader_closed=true; }
            if (b==1 && p->writer) { p->writer->writer_closed=true; }
            ++network_generation;
            return 0;
        }
        if (a==UOS_NFD_WRITE && (b==1 || b==2)) {
            char text[4096];
            if (d>sizeof(text)) { return UOS_EFAULT; }
            if (!d) { return 0; }
            if (!copy_from_user(p,text,c,(size_t)d)) { return UOS_EFAULT; }
            if (b==1 && p->writer) { return pipe_write(p,text,(size_t)d); }
            if (b==1 && p->staged_output) { return stream_pipe_output(p->staged_output,text,(size_t)d); }
            if (b==1 && p->output) {
                if (d>DATA_V5_FILE_BYTES-p->output_size) { p->output_full=true;return UOS_ENOSPC; }
                memcpy(p->output+p->output_size,text,(size_t)d);p->output_size+=(size_t)d;
                return (int64_t)d;
            }
            rv_write(text,(size_t)d);
            return (int64_t)d;
        }
        if (a==UOS_NFD_READ && !b && p->streaming) {
            char text[512];
            if (d>sizeof(text)) { return UOS_ERROR; }
            if (!d) { return 0; }
            int64_t writable=prepare_user_write(p,c,(size_t)d);
            if (writable<0) { return writable; }
            int64_t result=p->reader ? pipe_read(p,text,(size_t)d) :
                p->input_file ? file_read(&p->files[p->input_file-1],text,(size_t)d) : 0;
            return result>0 && !copy_to_user(p,c,text,(size_t)result) ? UOS_EFAULT : result;
        }
        if (a==UOS_NFD_OPEN) {
            if (d>UINT32_MAX || !path_copy(p,b,c,path)) { return UOS_ERROR; }
            if (equals(path,"/dev/ourhv")) {
                if ((d&~(uint64_t)(UOS_READ|UOS_WRITE|UOS_CLOEXEC)) || !rv_hv_available()) { return UOS_ERROR; }
                if (p->hv_fd) { return UOS_EBUSY; }
                p->hv_fd=true;return RV_HV_FD;
            }
            unsigned fd=free_numbered_slot(p);
            if (!fd) { return UOS_ENOSPC; }
            int64_t handle=open_file(p,path,(unsigned)d);
            if (handle<0) { return handle; }
            struct file *file=&p->files[handle-1];
            file->numbered=fd;
            if (file->v7 && ourfs_v7_file_id(&v7_volume,file->path,&file->record_inode)!=FS_OK) {
                (void)close_file(p,file);
                return UOS_ERROR;
            }
            return fd;
        }
        unsigned handle=numbered_file(p,b);
        if (handle && a==UOS_NFD_LOCK) {
            int64_t result=record_call(p,handle,c);
            if (!result) { resume_record_child(p,false); }
            return result;
        }
        if (handle) {
            uint64_t native[32]={0};
            native[RV_A0]=handle;native[RV_A1]=c;native[RV_A2]=d;
            switch (a) {
            case UOS_NFD_READ:native[RV_A7]=UOS_SYS_READ;break;
            case UOS_NFD_WRITE:native[RV_A7]=UOS_SYS_WRITE_FILE;break;
            case UOS_NFD_CLOSE:native[RV_A7]=UOS_SYS_CLOSE;break;
            case UOS_NFD_SEEK:native[RV_A7]=UOS_SYS_SEEK;break;
            case UOS_NFD_SYNC:native[RV_A7]=UOS_SYS_SYNC;break;
            case UOS_NFD_FSTAT:if (d) { return UOS_ERROR; }native[RV_A7]=UOS_SYS_FSTAT;break;
            default:return UOS_ERROR;
            }
            return syscall(p,native);
        }
        if (a==UOS_NFD_CLOSE) {
            if (b!=RV_HV_FD || !p->hv_fd) { return UOS_EBADF; }
            p->hv_fd=false;
            rv_hv_owner_close((uintptr_t)p);
            return 0;
        }
        if (a==UOS_NFD_IOCTL) {
            uint64_t size=regs[RV_A3+1];
            if (b!=RV_HV_FD || !p->hv_fd) { return UOS_EBADF; }
            uint8_t copy[424];
            if (size>sizeof(copy)) { return UOS_ERROR; }
            if (size && !copy_from_user(p,copy,d,(size_t)size)) { return UOS_EFAULT; }
            set_deadline(UINT64_MAX);
            int64_t r=rv_hv_ioctl((uintptr_t)p,(unsigned)c,copy,(size_t)size);
            set_deadline(p->deadline);
            if (!r && size && !copy_to_user(p,d,copy,(size_t)size)) { return UOS_EFAULT; }
            return r;
        }
        if (a==UOS_NFD_READ || a==UOS_NFD_WRITE || a==UOS_NFD_TCP_SHUTDOWN || a==UOS_NFD_FSTAT) { return UOS_EBADF; }
        return UOS_ERROR;
    }
    case UOS_SYS_ALLOC_PAGES:
        if (!a || a>16) { return UOS_ERROR; }
        return rv_vm_map(p,0,a*RV_PAGE,UOS_READ|UOS_WRITE,UOS_MAP_ANON|UOS_MAP_PRIVATE);
    case UOS_SYS_FREE_PAGES:
        return rv_vm_unmap(p,a,0,true);
    case UOS_SYS_RESIZE_PAGES:
        return rv_vm_resize(p,a,b);
    case UOS_SYS_MMAP:
        return d&UOS_MAP_ANON ? rv_vm_map(p,a,b,c,d) : rv_vm_map_file(p,a,b,c,d,regs[14],regs[15]);
    case UOS_SYS_MSYNC:
        if (!b || a%RV_PAGE || b%RV_PAGE || b>UINT64_MAX-a) { return UOS_ERROR; }
        for (unsigned i=0;i<RV_REGION_MAX;++i) {
            const struct rv_region *r=&p->regions[i];
            if (r->used && a>=r->base && a+b<=r->base+(uint64_t)r->pages*RV_PAGE) { return 0; }
        }
        return UOS_ENOENT;
    case UOS_SYS_MUNMAP:
        return rv_vm_unmap(p,a,b,false);
    case UOS_SYS_MPROTECT:
        return rv_vm_protect(p,a,b,c);
    case UOS_SYS_FUTEX_WAIT:case UOS_SYS_FUTEX_WAKE:
        return rv_pi_call(p,a,b,call==UOS_SYS_FUTEX_WAKE);
    case UOS_SYS_SPAWN:case UOS_SYS_SPAWN_EX:case UOS_SYS_SPAWN_IO:case UOS_SYS_SPAWN_APPEND:
        if (a%_Alignof(struct app_args)) { return UOS_EFAULT; }
        return spawn(p,a,b,call==UOS_SYS_SPAWN ? 0 : c,call==UOS_SYS_SPAWN_EX ? d :
                     call==UOS_SYS_SPAWN_APPEND ? UOS_SPAWN_STDOUT_APPEND : 0);
    case UOS_SYS_FORK:return fork_app(p,regs);
    case UOS_SYS_WAIT:
        if (!a || a!=p->child) { return UOS_ERROR; }
        resume_record_child(p,true);
        p->child=0;return p->child_status;
    case UOS_SYS_CHILD_FAULT:case UOS_SYS_CHILD_CORE: {
        if (!a || a!=p->child) { return UOS_ECHILD; }
        if (p->child_pending) { return UOS_EAGAIN; }
        struct uos_child_core core=p->child_fault;
        core.fault.pid=a;
        if (call==UOS_SYS_CHILD_CORE) {
            if (c!=sizeof(core) || d) { return UOS_ERROR; }
            if (!core.version) { return UOS_ENOENT; }
            return copy_to_user(p,b,&core,sizeof(core)) ? 0 : UOS_EFAULT;
        }
        if (!core.version) {
            core.fault.code=(uint32_t)p->child_status;
            core.fault.reason=p->child_status==124 ? UOS_STOP_TIMEOUT : UOS_STOP_EXIT;
        }
        return copy_to_user(p,b,&core.fault,sizeof(core.fault)) ? 0 : UOS_EFAULT;
    }
    case UOS_SYS_CHILD_POLL: {
        if (!a || a!=p->child) { return UOS_ECHILD; }
        if (p->child_pending && rv_time()>=(p+1)->record_until) { resume_record_child(p,false); }
        struct uos_child_info info={.pid=a,.state=p->child_pending ? UOS_PROCESS_FILE_LOCK_WAIT : UOS_PROCESS_EXITED,
                                    .finished=!p->child_pending,.exit_code=p->child_status};
        return copy_to_user(p,b,&info,sizeof(info)) ? 0 : UOS_EFAULT;
    }
    case UOS_SYS_SIGNAL_SEND:
        if (!a || a!=p->child || !p->child_pending) { return UOS_ECHILD; }
        if (b!=UOS_SIGUSR1) { return UOS_ERROR; }
        (p+1)->record_interrupted=true;
        resume_record_child(p,false);
        return 0;
    case UOS_SYS_ENV_GET: {
        char name[5];
        if (b!=4 || !copy_from_user(p,name,a,4)) { return b!=4 ? UOS_ENOENT : UOS_EFAULT; }
        if (name[0]!='P' || name[1]!='A' || name[2]!='T' || name[3]!='H') { return UOS_ENOENT; }
        static const char search[]="/boot";
        if (d<sizeof(search)) { return UOS_ENOSPC; }
        return copy_to_user(p,c,search,sizeof(search)) ? (int64_t)(sizeof(search)-1) : UOS_EFAULT;
    }
    case UOS_SYS_STAT:case UOS_SYS_READDIR: {
        bool stat=call==UOS_SYS_STAT;
        uint64_t address=stat ? c : d;
        struct uos_entry entry={0};
        if (address%_Alignof(struct uos_entry) || !path_copy(p,a,b,path)) { return UOS_EFAULT; }
        if (stat) {
            int64_t r=stat_file(p,path,&entry);
            return r<0 ? r : copy_to_user(p,address,&entry,sizeof(entry)) ? r : UOS_EFAULT;
        }
        if (c>=UOS_DIRECTORY_ENTRIES) { return UOS_ERROR; }
        struct listing list={.remaining=(unsigned)c};
        const char *fat=boot_path(p,path);
        char relative[RAMFS_PATH_MAX];
        bool data=data_route(p,path);
        if (data && !data_path(p,path,relative)) { return UOS_ERROR; }
        enum fs_result r=data ? data_list(relative,list_ram,&list) :
            fat ? fat32_list(&boot,fat,list_boot,&list) :
            ramfs_list(p->cwd<0 ? 0 : p->cwd,path,list_ram,&list);
        if (r!=FS_OK) { return UOS_ENOENT; }
        if (list.found && !copy_to_user(p,address,&list.entry,sizeof(list.entry))) { return UOS_EFAULT; }
        return list.found;
    }
    case UOS_SYS_CHDIR:
        if (!path_copy(p,a,b,path)) { return UOS_EFAULT; }
        if (equals(path,"/boot") || equals(path,"/boot/")) { p->cwd=BOOT_CWD;return 0; }
        if ((p->cwd==BOOT_CWD || (p->cwd==DATA_CWD && equals(p->data_cwd,"/"))) && equals(path,"..")) {
            p->cwd=0;return 0;
        }
        if (data_route(p,path)) {
            bool directory;
            uint64_t bytes;
            char relative[RAMFS_PATH_MAX];
            if (!data_path(p,path,relative) || text_length(relative)>=sizeof(path)-5 ||
                data_stat(relative,&directory,&bytes)!=FS_OK || !directory) { return UOS_ENOENT; }
            memcpy(p->data_cwd,relative,text_length(relative)+1);p->cwd=DATA_CWD;
            return 0;
        }
        return ramfs_chdir(p->cwd<0 ? 0 : p->cwd,path,&p->cwd)==FS_OK ? 0 : UOS_ENOENT;
    case UOS_SYS_OPEN:
        return path_copy(p,a,b,path) ? open_file(p,path,(unsigned)c) : UOS_EFAULT;
    case UOS_SYS_FSTAT: {
        if (!a || a>HANDLES || !p->files[a-1].live) { return UOS_EBADF; }
        const struct file *f=&p->files[a-1];
        struct uos_file_info info={.bytes=f->size,.offset=f->offset,.flags=f->flags&(UOS_READ|UOS_WRITE)};
        return copy_to_user(p,b,&info,sizeof(info)) ? 0 : UOS_EFAULT;
    }
    case UOS_SYS_CLOSE: {
        if (!a || a>HANDLES || !p->files[a-1].live) { return UOS_EBADF; }
        int64_t result=close_file(p,&p->files[a-1]);
        resume_record_child(p,false);
        return result;
    }
    case UOS_SYS_SEEK: {
        if (!a || a>HANDLES || !p->files[a-1].live) { return UOS_EBADF; }
        struct file *file=&p->files[a-1];
        if (c>UOS_SEEK_END) { return UOS_ERROR; }
        uint64_t base=c==UOS_SEEK_SET ? 0 : c==UOS_SEEK_CUR ? file->offset : file->size;
        uint64_t cap=file->writable && file->v7 ? ourfs_v7_write_limit(&v7_volume) : file->size;
        uint64_t offset=base+b;
        if (offset>cap || ((int64_t)b>=0 ? offset<base : offset>base)) { return UOS_ERROR; }
        file->offset=offset;
        return (int64_t)offset;
    }
    case UOS_SYS_READ:case UOS_SYS_PREAD: {
        if (!a || a>HANDLES || !p->files[a-1].live) { return UOS_EBADF; }
        if (c>4096) { return UOS_ERROR; }
        int64_t ready=prepare_user_write(p,b,(size_t)c);
        if (ready<0) { return ready; }
        uint8_t buf[4096];
        struct file *file=&p->files[a-1];
        struct file positioned=*file;
        positioned.offset=d;
        int64_t r=file_read(call==UOS_SYS_PREAD ? &positioned : file,buf,(size_t)c);
        if (r>0 && !copy_to_user(p,b,buf,(size_t)r)) { return UOS_EFAULT; }
        return r;
    }
    case UOS_SYS_WRITE_FILE:case UOS_SYS_PWRITE: {
        if (!a || a>HANDLES || !p->files[a-1].live) { return UOS_EBADF; }
        struct file *file=&p->files[a-1];
        bool positioned=call==UOS_SYS_PWRITE;
        if (!file->writable || !(file->flags&UOS_WRITE)) { return UOS_EACCES; }
        if (c>4096 || !check_user_range(p,b,(size_t)c,USER_R)) { return UOS_EFAULT; }
        if (!c) { return 0; }
        if (file->v7) {
            bool directory;
            uint64_t size;
            enum fs_result stat=data_stat(file->path,&directory,&size);
            if (stat!=FS_OK || directory) { return stat==FS_OK ? UOS_ERROR : data_error(stat); }
            size_t at=positioned ? d : (file->flags&UOS_APPEND) ? size : file->offset;
            size_t limit=ourfs_v7_write_limit(&v7_volume);
            if (at>limit || c>limit-at) { return UOS_ENOSPC; }
            uint8_t buf[4096];
            if (!copy_from_user(p,buf,b,(size_t)c)) { return UOS_EFAULT; }
            size_t end=at+(size_t)c;
            size_t new_size=size>end ? size : end;
            enum fs_result result=v7_replace(file->path,new_size,at,buf,(size_t)c,true);
            if (result!=FS_OK) { return data_error(result); }
            if (!positioned) { file->offset=end; }
            file->size=new_size;
            return (int64_t)c;
        }
        size_t at=positioned ? d : (file->flags&UOS_APPEND) ? file->size : file->offset;
        if (at>file->capacity || c>file->capacity-at) { return UOS_ENOSPC; }
        if (!copy_from_user(p,file->buf+at,b,(size_t)c)) { return UOS_EFAULT; }
        if (at>file->size) { memset(file->buf+file->size,0,at-file->size); }
        size_t end=at+(size_t)c;
        if (!positioned) { file->offset=end; }
        if (end>file->size) { file->size=end; }
        return (int64_t)c;
    }
    case UOS_SYS_SYNC:return data_error(data_sync());
    case UOS_SYS_REPLACE:case UOS_SYS_MKDIR:case UOS_SYS_REMOVE:case UOS_SYS_RENAME: {
        if (!path_copy(p,a,b,path)) { return UOS_EFAULT; }
        if (!data_route(p,path) || !data_writable()) { return UOS_EACCES; }
        char relative[RAMFS_PATH_MAX];
        if (!data_path(p,path,relative)) { return UOS_ERROR; }
        if (call!=UOS_SYS_MKDIR && v7_path_busy(relative,true,call!=UOS_SYS_REPLACE)) { return UOS_EBUSY; }
        if (call==UOS_SYS_MKDIR || call==UOS_SYS_REMOVE) {
            return data_error(data_namespace(call,relative,NULL,c!=0));
        }
        if (call==UOS_SYS_RENAME) {
            char other[RAMFS_PATH_MAX],target[RAMFS_PATH_MAX];
            if (!path_copy(p,c,d,other)) { return UOS_EFAULT; }
            if (!data_route(p,other)) { return UOS_EXDEV; }
            if (!data_path(p,other,target)) { return UOS_ERROR; }
            if (v7_path_busy(target,true,true)) { return UOS_EBUSY; }
            return data_error(data_namespace(call,relative,target,false));
        }
        uint8_t *payload=NULL;
        if (d>(v7_volume.inode_count ? ourfs_v7_write_limit(&v7_volume) : DATA_V5_FILE_BYTES)) { return UOS_EFAULT; }
        if (d && !check_user_range(p,c,(size_t)d,USER_R)) { return UOS_EFAULT; }
        if (d) {
            payload=kmalloc((size_t)d);
            if (!payload) { return UOS_ENOMEM; }
            if (!copy_from_user(p,payload,c,(size_t)d)) { (void)kfree(payload);return UOS_EFAULT; }
        }
        enum fs_result r=data_replace(relative,payload ? (const char *)payload : "",(size_t)d);
        if (payload && !kfree(payload)) { rv_fail("RV64 replace buffer release"); }
        return r==FS_OK ? (int64_t)d : data_error(r);
    }
    default:return UOS_ERROR;
    }
}

unsigned rv_runtime_trap(uint64_t *regs,uint64_t cause)
{
    unsigned hart=rv_hart();
    struct app *p=running[hart];
    bool timer=cause==(UINT64_C(1)<<63|5);
    uint64_t fault_addr=0;
    if (!timer && cause!=8) { __asm__ volatile("csrr %0,stval" : "=r"(fault_addr)); }
    if (!p->user_trapped) { p->user_trapped=rv_time(); }
    if (timer) { __atomic_fetch_or(&preempted_harts,1u<<hart,__ATOMIC_RELAXED); }
    if (hart!=owner_hart) {
        /* Only U-mode runs here. The boot hart replays synchronous traps,
         * keeping file, network, pipe, and page operations on their owner. */
        p->deferred=!timer || rv_time()>=p->deadline;
    } else if (timer) {
        if ((!p->streaming && !p->deferred) || rv_time()>=p->deadline) { return finish(p,124); }
    } else {
        bool deferred=p->deferred;
        p->deferred=false;
        if (cause==15) {
            uint64_t address=fault_addr;
            if (address>=RV_USER_CODE && address<USER_TOP) {
                unsigned slot=(unsigned)((address-RV_USER_CODE)/RV_PAGE);
                if ((p->leaf[slot]&USER_COW) && make_private(p,slot)) {
                    if (deferred) { goto yield; }
                    return 0;
                }
            }
        }
        if (cause!=8) {
            bool address=cause==0 || cause==1 || cause==4 || cause==5 || cause==6 || cause==7 ||
                cause==12 || cause==13 || cause==15;
            p->fault=(struct uos_child_core){.version=UOS_CORE_VERSION,.architecture=UOS_CORE_RISCV64,.register_count=32,
                .fault={.pc=regs[RV_SEPC],.esr=cause,.far=address ? fault_addr : 0,.reason=UOS_STOP_FAULT,
                    .code=125,.flags=address ? UOS_FAULT_FAR_VALID : 0},.stack_pointer=regs[2],.status=regs[RV_SSTATUS]};
            memcpy(p->fault.registers,regs,sizeof(p->fault.registers));
            p->fault.registers[0]=0;
            memcpy(p->fault.image_sha256,p->image_sha256,sizeof(p->image_sha256));
            rv_print("RV64: user exception\n");return finish(p,125);
        }
        if (regs[RV_A7]==UOS_SYS_EXIT) { return finish(p,(int)(regs[RV_A0]&255)); }
        regs[RV_SEPC]+=4;
        int64_t result=syscall(p,regs);
        if (p->pipe_wait==PIPE_READY) {
            regs[RV_A0]=(uint64_t)result;
            if (deferred) { goto yield; }
            return 0;
        }
        regs[RV_SEPC]-=4;
    }
yield:
    memcpy(p->context,regs,sizeof(p->context));
    p->entry=regs[RV_SEPC];p->resumed=true;
    rv_satp(rv_kernel_satp);
    return 1;
}
void rv_runtime_boot(const uint64_t *kernel_root,const struct platform_boot *handoff,const struct memory_range *arena)
{
    struct block_device device;
    if (!platform_storage_attach(&device,(uintptr_t)handoff->table.base)) { rv_print("RV64: no VirtIO block boot disk\n");return; }
    if (fat32_mount(&boot,&device)!=FS_OK) { rv_fail("RV64 FAT32 boot volume"); }
    rv_print("PASS: RV64 VirtIO block mounted read-only FAT32 /boot\n");
    struct memory_map map={.ram={*arena},.ram_count=1};
    uint64_t work;
    if (!memory_claim_pmm(&map,&work) ||
        !pages_init(&map,(void *)(uintptr_t)work,memory_pmm_workspace_bytes(&map)) ||
        !heap_init() || ramfs_init("qemu-rv64")!=FS_OK) { rv_fail("RV64 shared PMM, heap or RAMFS"); }
    rv_print("PASS: RV64 shared buddy PMM, slab heap and RAMFS initialized\n");
    enum fs_result mounted=mount_v7(&device);
    if (mounted==FS_OK) {
        rv_print(v7_writable() ? "RV64 persistent /data: OurFS v7 writable\n" : "RV64 persistent /data: OurFS v7 read-only\n");
    } else if (mounted==FS_UNSUPPORTED && persist_mount(&data_volume,&device)==FS_OK) {
        rv_print("RV64 persistent /data: writable\n");
    } else { rv_print("RV64 persistent /data unavailable\n"); }
    (void)virtio_rng_ready();
    (void)rv_net_start();
    struct page_stats before=pages_stats();
    struct heap_stats heap_before=heap_get_stats();
    struct app_args args;
    shared_root=kernel_root;owner_hart=rv_hart();
    worker_online=rv_smp_ensure_worker(owner_hart);
    virtio_mmio_inventory(rv_print);
    if (!platform_bringup(rv_print,&rv_platform_ops)) { rv_fail("RV64 platform checks"); }
    platform_memory_report(rv_print);
    if (!app_args_parse("/boot/SHELL.ELF",&args) || !load(apps,&args)) { rv_fail("RV64 load SHELL.ELF"); }
    execute(apps,UINT64_MAX,NULL);
    int result=apps[0].status;
    release(apps);
    for (unsigned i=0;i<sizeof(user_page_refs);++i) {
        if (user_page_refs[i]) { rv_fail("RV64 shell leaked a user page reference"); }
    }
    for (unsigned i=0;i<LIB_PAGES;++i) {
        if (library_pages[i]) { rv_fail("RV64 shell leaked a library page"); }
    }
    if (result || udp_open_count() || tcp_open_count() || pages_stats().free_pages!=before.free_pages ||
        heap_get_stats().objects!=heap_before.objects || !heap_check() ||
        ((v7_volume.inode_count || (data_volume.ready && device.write)) && data_sync()!=FS_OK) ||
        platform_storage_quiesce()!=BLOCK_OK) { rv_fail("RV64 shell exit or resource cleanup"); }
    if (!rv_net_stop()) { rv_fail("RV64 network shutdown"); }
    if (cow_copies && cow_promotions) {
        rv_print("PASS: RV64 fork copied shared pages and promoted private pages on write\n");
    }
    if (worker_dispatches) { rv_print("PASS: RV64 foreground children ran on the secondary hart\n"); }
    if (pipeline_overlaps) { rv_print("PASS: RV64 pipeline user slices overlapped across harts\n"); }
    if (preempted_harts==((1u<<RV_HARTS)-1)) { rv_print("PASS: RV64 timer preempted user execution on both harts\n"); }
    if (library_text_reuses && library_rodata_reuses) {
        rv_print("PASS: RV64 shared resident library pages and released all mappings\n");
    }
    if (network_parks) { rv_print("PASS: RV64 socket readiness parked on interrupts and deadlines\n"); }
    rv_print("PASS: RV64 native shell exited and restored allocator baseline\n");
}
