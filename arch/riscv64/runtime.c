#include "virt.h"
#include "app_args.h"
#include "cpu.h"
#include "elf_app.h"
#include "fat32.h"
#include "heap.h"
#include "memory.h"
#include "user_abi.h"
#include <string.h>

enum { IMAGE_PAGES=64,STACK_PAGES=16,STACK_FIRST=IMAGE_PAGES+1,USER_PAGES=STACK_FIRST+STACK_PAGES+1,
       DEPTH=4, HANDLES=8, USER_R=2,USER_W=4,USER_X=8,BOOT_CWD=-1 };
#define USER_TOP (RV_USER_CODE+(STACK_FIRST+STACK_PAGES)*RV_PAGE)

struct file {
    struct fat32_entry entry;
    char path[RAMFS_PATH_MAX];
    size_t size,offset;
    bool fat,live;
};
struct app {
    _Alignas(RV_PAGE) uint64_t root[512],middle[512],leaf[512];
    uint64_t backing,entry,child,deadline;
    struct app_args args;
    struct file files[HANDLES];
    int cwd,status,child_status;
    bool heap;
};

static struct app apps[DEPTH];
static struct app *running;
static struct fat32_volume boot;
static const uint64_t *shared_root;
static uint64_t next_pid=1;
static unsigned owner_hart;
static bool skip_lf;

static uint64_t pte(uint64_t address) { return address>>2; }
static void map_page(struct app *app,unsigned slot,unsigned flags)
{
    app->leaf[slot]=pte(app->backing+slot*RV_PAGE)|0xd1|flags;
}
static void *user_buffer(struct app *app,uint64_t address,size_t size,unsigned rights)
{
    if (address<RV_USER_CODE) { return NULL; }
    uint64_t offset=address-RV_USER_CODE;
    if (offset>=USER_PAGES*RV_PAGE || size>USER_PAGES*RV_PAGE-offset) { return NULL; }
    uint64_t end=(offset+(size ? size-1 : 0))/RV_PAGE;
    for (uint64_t i=offset/RV_PAGE;i<=end;++i) {
        if ((app->leaf[i]&(1|rights))!=(1|rights)) { return NULL; }
    }
    return (void *)(uintptr_t)(app->backing+offset);
}
static bool equals(const char *a,const char *b)
{
    while (*a && *a==*b) { ++a;++b; }
    return *a==*b;
}
static bool path_copy(struct app *app,uint64_t address,uint64_t length,char path[RAMFS_PATH_MAX])
{
    if (!length || length>=RAMFS_PATH_MAX) { return false; }
    const char *data=user_buffer(app,address,(size_t)length,USER_R);
    if (!data) { return false; }
    for (size_t i=0;i<length;++i) {
        if (!data[i]) { return false; }
        path[i]=data[i];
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
static bool prepare(struct app *p)
{
    if (!page_alloc_run(USER_PAGES,&p->backing)) { return false; }
    memset((void *)(uintptr_t)p->backing,0,USER_PAGES*RV_PAGE);
    memcpy(p->root,shared_root,RV_PAGE);
    p->root[RV_USER_CODE>>30]=pte((uintptr_t)p->middle)|1;
    p->middle[0]=pte((uintptr_t)p->leaf)|1;
    for (unsigned i=STACK_FIRST;i<STACK_FIRST+STACK_PAGES;++i) { map_page(p,i,USER_R|USER_W); }
    return true;
}
static void release(struct app *p)
{
    if (p->backing && !page_free_run(p->backing,USER_PAGES)) { rv_fail("RV64 user pages leaked"); }
    memset(p,0,sizeof(*p));
}
static bool load(struct app *app,const struct app_args *args)
{
    struct fat32_entry entry;
    const char *path=boot_path(app,args->bytes);
    if (!path || fat32_lookup(&boot,path,&entry)!=FS_OK || entry.directory ||
        !entry.size || entry.size>IMAGE_PAGES*RV_PAGE) { return false; }
    void *image=kmalloc(entry.size);
    if (!image) { return false; }
    struct app_image_plan plan;
    size_t got;
    bool ok=fat32_read(&boot,&entry,0,image,entry.size,&got)==FS_OK && got==entry.size &&
        app_elf_plan(image,entry.size,&plan)==APP_ELF_OK &&
        plan.end<=RV_USER_CODE+IMAGE_PAGES*RV_PAGE && prepare(app);
    if (ok) {
        for (unsigned i=0;i<plan.count;++i) {
            const struct app_segment *seg=&plan.segments[i];
            uint64_t start=seg->vaddr-RV_USER_CODE;
            unsigned rights=USER_R|(seg->flags&APP_PF_W ? USER_W : 0)|(seg->flags&APP_PF_X ? USER_X : 0);
            for (uint64_t page=0;page<seg->memsz;page+=RV_PAGE) { map_page(app,(unsigned)((start+page)/RV_PAGE),rights); }
            memcpy((void *)(uintptr_t)(app->backing+start),(const char *)image+seg->offset,seg->filesz);
        }
        app->entry=plan.entry;
        app->args=*args;
    }
    if (!kfree(image)) { rv_fail("RV64 ELF staging release"); }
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
    struct app *parent=running;
    app->deadline=deadline;
    running=app;
    set_deadline(deadline);
    rv_enter(app->entry,USER_TOP,address_space(app),0,regs);
    running=parent;
    if (parent) { rv_satp(address_space(parent)); }
    set_deadline(parent ? parent->deadline : UINT64_MAX);
    if (status&2) { __asm__ volatile("csrsi sstatus,2" ::: "memory"); }
}

bool rv_runtime_active(void) { return rv_hart()==owner_hart && running; }
static unsigned finish(struct app *app,int status)
{
    app->status=status;
    rv_satp(rv_kernel_satp);
    return 1;
}
static int64_t read_line(struct app *app, char *line,size_t capacity)
{
    size_t length=0;
    bool overflow=false;
    for (;;) {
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
static int64_t stat_file(struct app *p,const char *path,struct uos_entry *out)
{
    const char *fat=boot_path(p,path);
    struct listing list={0};
    if (fat) {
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

static int64_t open_file(struct app *app,const char *path)
{
    for (unsigned i=0;i<HANDLES;++i) {
        struct file *file=&app->files[i];
        if (file->live) { continue; }
        const char *fat=boot_path(app,path),*bytes;
        if (fat) {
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
        return i+1;
    }
    return UOS_ENOSPC;
}

static int64_t spawn(struct app *p,const struct app_args *args,uint64_t seconds,uint64_t io,uint64_t flags)
{
    if (!app_args_valid(args) || io ||
        (flags&~(UOS_SPAWN_TERMINAL_IDLE|UOS_SPAWN_INHERIT_STREAMS)) ||
        !seconds || seconds>UOS_SPAWN_TIMEOUT_MAX || p->child || p==&apps[DEPTH-1]) { return UOS_ERROR; }
    struct app *child=p+1;
    child->cwd=p->cwd;
    if (!load(child,args)) { release(child);return UOS_ENOENT; }
    uint64_t deadline=rv_time()+seconds*timer_frequency();
    execute(child,deadline<p->deadline ? deadline : p->deadline,NULL);
    p->child_status=child->status;p->child=next_pid++;
    release(child);
    return (int64_t)p->child;
}

static int64_t fork_app(struct app *p,uint64_t *regs)
{
    if (p->child || p==&apps[DEPTH-1]) { return UOS_EBUSY; }
    struct app *child=p+1;
    if (!prepare(child)) { return UOS_ENOSPC; }
    memcpy((void *)(uintptr_t)child->backing,(const void *)(uintptr_t)p->backing,USER_PAGES*RV_PAGE);
    for (unsigned i=0;i<USER_PAGES;++i) {
        if (p->leaf[i]&1) { map_page(child,i,(unsigned)(p->leaf[i]&(USER_R|USER_W|USER_X))); }
    }
    child->args=p->args;child->cwd=p->cwd;child->heap=p->heap;
    memcpy(child->files,p->files,sizeof(child->files));
    uint64_t copy[32];
    memcpy(copy,regs,sizeof(copy));copy[RV_A0]=0;
    child->entry=regs[RV_SEPC];
    execute(child,p->deadline,copy);
    p->child_status=child->status;p->child=next_pid++;
    release(child);
    return (int64_t)p->child;
}

static int64_t syscall(struct app *p,uint64_t *regs)
{
    uint64_t a=regs[RV_A0],b=regs[RV_A1],c=regs[RV_A2],d=regs[RV_A3],call=regs[RV_A7];
    char path[RAMFS_PATH_MAX];
    switch (call) {
    case UOS_SYS_WRITE: {
        const char *text=b<=4096 ? user_buffer(p,a,(size_t)b,USER_R) : NULL;
        if (!text) { return UOS_EFAULT; }
        rv_write(text,(size_t)b);return (int64_t)b;
    }
    case UOS_SYS_TIME_MS:return (int64_t)(rv_time()/(timer_frequency()/1000));
    case UOS_SYS_TIME_US:return (int64_t)(rv_time()/(timer_frequency()/1000000));
    case UOS_SYS_ARGC:return p->args.count;
    case UOS_SYS_ARG: {
        if (a>=p->args.count) { return UOS_ERROR; }
        const char *arg=p->args.bytes+p->args.offset[a];
        size_t len=0;
        while (arg[len]) { ++len; }
        void *out=c>len ? user_buffer(p,b,len+1,USER_W) : NULL;
        if (!out) { return UOS_EFAULT; }
        memcpy(out,arg,len+1);return (int64_t)len;
    }
    case UOS_SYS_GETCWD: {
        if (p->cwd==BOOT_CWD) { memcpy(path,"/boot",6); }
        else if (ramfs_pwd(p->cwd,path,sizeof(path))!=FS_OK) { return UOS_ERROR; }
        size_t length=0;
        while (path[length]) { ++length; }
        void *out=b>length ? user_buffer(p,a,length+1,USER_W) : NULL;
        if (!out) { return UOS_EFAULT; }
        memcpy(out,path,length+1);return (int64_t)length;
    }
    case UOS_SYS_READLINE:case UOS_SYS_READLINE_EDIT: {
        char *out=b && b<=4096 ? user_buffer(p,a,(size_t)b,USER_W) : NULL;
        return out ? read_line(p,out,(size_t)b) : UOS_EFAULT;
    }
    case UOS_SYS_ALLOC_PAGES:
        if (a!=1 || p->heap) { return UOS_ENOSPC; }
        p->heap=true;map_page(p,USER_PAGES-1,USER_R|USER_W);
        rv_satp(address_space(p));return USER_TOP;
    case UOS_SYS_FREE_PAGES:
        if (a!=USER_TOP || !p->heap) { return UOS_ERROR; }
        memset((void *)(uintptr_t)(p->backing+(USER_PAGES-1)*RV_PAGE),0,RV_PAGE);
        p->leaf[USER_PAGES-1]=0;p->heap=false;rv_satp(address_space(p));return 0;
    case UOS_SYS_SPAWN:case UOS_SYS_SPAWN_EX:
        if (a%_Alignof(struct app_args)) { return UOS_EFAULT; }
        return spawn(p,user_buffer(p,a,sizeof(struct app_args),USER_R),b,
                     call==UOS_SYS_SPAWN ? 0 : c,call==UOS_SYS_SPAWN ? 0 : d);
    case UOS_SYS_FORK:return fork_app(p,regs);
    case UOS_SYS_WAIT:
        if (!a || a!=p->child) { return UOS_ERROR; }
        p->child=0;return p->child_status;
    case UOS_SYS_ENV_GET:return UOS_ENOENT;
    case UOS_SYS_STAT:case UOS_SYS_READDIR: {
        bool stat=call==UOS_SYS_STAT;
        uint64_t address=stat ? c : d;
        if (address%_Alignof(struct uos_entry)) { return UOS_EFAULT; }
        struct uos_entry *entry=user_buffer(p,address,sizeof(*entry),USER_W);
        if (!entry || !path_copy(p,a,b,path)) { return UOS_EFAULT; }
        if (stat) { return stat_file(p,path,entry); }
        if (c>=UOS_DIRECTORY_ENTRIES) { return UOS_ERROR; }
        struct listing list={.remaining=(unsigned)c};
        const char *fat=boot_path(p,path);
        enum fs_result r=fat ? fat32_list(&boot,fat,list_boot,&list) :
            ramfs_list(p->cwd<0 ? 0 : p->cwd,path,list_ram,&list);
        if (r!=FS_OK) { return UOS_ENOENT; }
        if (list.found) { *entry=list.entry; }
        return list.found;
    }
    case UOS_SYS_CHDIR:
        if (!path_copy(p,a,b,path)) { return UOS_EFAULT; }
        if (equals(path,"/boot") || equals(path,"/boot/")) { p->cwd=BOOT_CWD;return 0; }
        if (p->cwd==BOOT_CWD && equals(path,"..")) { p->cwd=0;return 0; }
        return ramfs_chdir(p->cwd<0 ? 0 : p->cwd,path,&p->cwd)==FS_OK ? 0 : UOS_ENOENT;
    case UOS_SYS_OPEN:
        if (c!=UOS_READ) { return UOS_EACCES; }
        return path_copy(p,a,b,path) ? open_file(p,path) : UOS_EFAULT;
    case UOS_SYS_CLOSE:
        if (!a || a>HANDLES || !p->files[a-1].live) { return UOS_EBADF; }
        p->files[a-1].live=false;return 0;
    case UOS_SYS_READ: {
        if (!a || a>HANDLES || !p->files[a-1].live) { return UOS_EBADF; }
        struct file *file=&p->files[a-1];
        void *out=c<=4096 ? user_buffer(p,b,(size_t)c,USER_W) : NULL;
        if (!out) { return UOS_EFAULT; }
        size_t size=file->size-file->offset,count=0;
        if (size>c) { size=(size_t)c; }
        if (file->fat) {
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
    default:return UOS_ERROR;
    }
}

unsigned rv_runtime_trap(uint64_t *regs,uint64_t cause)
{
    struct app *p=running;
    if (cause==(UINT64_C(1)<<63|5)) { return finish(p,124); }
    if (cause!=8) { rv_print("RV64: user exception\n");return finish(p,125); }
    if (regs[RV_A7]==UOS_SYS_EXIT) { return finish(p,(int)(regs[RV_A0]&255)); }
    regs[RV_SEPC]+=4;
    regs[RV_A0]=(uint64_t)syscall(p,regs);
    return 0;
}
void rv_runtime_boot(const uint64_t *kernel_root,uintptr_t dtb)
{
    struct block_device device;
    if (!platform_storage_attach(&device,dtb)) { rv_print("RV64: no VirtIO block boot disk\n");return; }
    if (fat32_mount(&boot,&device)!=FS_OK) { rv_fail("RV64 FAT32 boot volume"); }
    rv_print("PASS: RV64 VirtIO block mounted read-only FAT32 /boot\n");
    struct memory_map map={.ram={{RV_ARENA,RV_ARENA_BYTES}},.ram_count=1};
    uint64_t work;
    if (!memory_claim_pmm(&map,&work) ||
        !pages_init(&map,(void *)(uintptr_t)work,memory_pmm_workspace_bytes(&map)) ||
        !heap_init() || ramfs_init("qemu-rv64")!=FS_OK) { rv_fail("RV64 shared PMM, heap or RAMFS"); }
    rv_print("PASS: RV64 shared buddy PMM, slab heap and RAMFS initialized\n");
    struct page_stats before=pages_stats();
    struct heap_stats heap_before=heap_get_stats();
    struct app_args args;
    shared_root=kernel_root;owner_hart=rv_hart();
    if (!app_args_parse("/boot/SHELL.ELF",&args) || !load(apps,&args)) { rv_fail("RV64 load SHELL.ELF"); }
    execute(apps,UINT64_MAX,NULL);
    int result=apps[0].status;
    release(apps);
    if (result || pages_stats().free_pages!=before.free_pages ||
        heap_get_stats().objects!=heap_before.objects || !heap_check() ||
        platform_storage_quiesce()!=BLOCK_OK) { rv_fail("RV64 shell exit or resource cleanup"); }
    rv_print("PASS: RV64 native shell exited and restored allocator baseline\n");
}
