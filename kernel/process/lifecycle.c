#include "process_internal.h"
#include "accounts.h"

static void service_disable(struct supervised_service *s);
static const struct uos_credentials *desktop_credentials;
static struct {
    char name[SERVICE_NAME_MAX+1];
    bool pending,restart;
    const char *result;
} desktop_service;

void proc_close_shared_descriptors(struct process *p)
{
    for (unsigned slot=0;slot<UOS_NUMBERED_FD_MAX;++slot) {
        if (p->numbered[slot].kind==FD_LOCAL || p->numbered[slot].object) { proc_numbered_close(p,slot); }
    }
}

bool proc_release(struct process *p)
{
    proc_clear_file_hash(p);
    proc_pi_cleanup(p);
    run_queue_remove(&proc_runnable,&p->ready_link);
    deadline_remove(&p->wake);
    futex_remove(&proc_futex_waits,&p->futex_link);
    proc_poll_close(p);
    (void)kfree(p->signals);
    p->signals=NULL;
    if (p->thread_stack) {
        struct process *space=proc_address_space(p);
        bool good=true;
        if (space && space->tables.ready) {
            uint64_t base=p->thread_stack;
            if (user_vm_unmap(&space->vm,space->tables.root.entries,space->asid,base,THREAD_STACK_BYTES)) { good=false; }
            else {
                proc_word_unmapped(space,base,THREAD_STACK_BYTES);
                if (!proc_charge_image(space,space->map_count,&space->tables)) { good=false; }
            }
        }
        bool released=proc_resize_charge(p,0);
        return good && released;
    }
    keyring_drop(p->owner);
    proc_close_shared_descriptors(p);
    proc_close_sockets(p->owner);proc_ipc_discard(p);proc_close_process_files(p->owner);
    bool good=proc_release_memory(p);
    if (!proc_release_vm(p) || !good) { return false; }
    return proc_resize_charge(p,0);
}

static bool load_segments(struct process *p,const struct app_image_plan *plan,
                          const unsigned char *image,bool share)
{
    for (unsigned i=0;i<plan->count;++i) {
        const struct app_segment *s=&plan->segments[i];
        if (user_mmap_address(s->vaddr)) { continue; }
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
        bool eager=p->debug_child || debug_rsp_attached();
#else
        bool eager=p->debug_child;
#endif
        if (!eager) {
            struct legacy_elf *backing=kvmalloc(sizeof(*backing)+s->filesz);
            if (!backing) { return false; }
            *backing=(struct legacy_elf){.next=p->lazy_elf,.segment=*s,.refs=1,.share=share};
            proc_copy(backing->data,image+s->offset,s->filesz);
            p->lazy_elf=backing;
            continue;
        }
        enum user_page_kind kind=s->flags&APP_PF_X ? USER_PAGE_RX : s->flags&APP_PF_W ? USER_PAGE_RW : USER_PAGE_RO;
        for (uint64_t at=0;at<s->memsz;at+=PAGE_SIZE) {
            unsigned bytes_here=at<s->filesz ? (unsigned)(s->filesz-at) : 0;
            if (bytes_here>PAGE_SIZE) { bytes_here=PAGE_SIZE; }
            if (!proc_load_elf_page(p,s->vaddr+at,kind,image+s->offset+(bytes_here ? at : 0),bytes_here,share)) { return false; }
        }
    }
    for (uint64_t va=p->stack_top-USER_STACK_INITIAL_PAGES*PAGE_SIZE;va<p->stack_top;va+=PAGE_SIZE) {
        if (!proc_allocate(p,va,USER_PAGE_RW)) { return false; }
    }
    enum user_mmu_result ur=user_mmu_build(&p->tables,(const uint64_t *)(uintptr_t)proc_kernel_root,
        p->maps,p->map_count,page_pool_range(PAGE_POOL_USER),&proc_table_ops);
    if (ur==USER_MMU_RELEASE) { proc_child_cleanup_failed=true; }
    if (ur!=USER_MMU_OK) { console_write("User mapping failed: ");console_write(user_mmu_result_text(ur));console_write("\n");return false; }
    for (unsigned i=0;i<plan->count;++i) {
        const struct app_segment *s=&plan->segments[i];
        if (user_mmap_address(s->vaddr) && !user_vm_load_segment(&p->vm,p->tables.root.entries,s,image,share)) { return false; }
    }
    return true;
}

bool proc_image_entropy(uint64_t *value)
{
    if (platform_random_bytes(value,sizeof(*value))==BLOCK_OK) { return true; }
    if (proc_entropy_dtb && platform_rng_prepare(proc_entropy_dtb) &&
        platform_random_bytes(value,sizeof(*value))==BLOCK_OK) { return true; }
    uint64_t isar;
    __asm__ volatile("mrs %0, id_aa64isar0_el1" : "=r"(isar));
    if (!(isar>>60)) { return false; }
    for (unsigned i=0;i<16;++i) {
        unsigned valid;
        __asm__ volatile("mrs %0, S3_3_C2_C4_0; cset %w1, ne" : "=r"(*value),"=r"(valid) :: "cc");
        if (valid) { return true; }
    }
    return false;
}

static bool relocation_store(void *context,uint64_t address,uint64_t value)
{
    struct process *p=context;
    struct user_translation page;
    if (!user_vm_lookup(&p->vm,address,&page) &&
        user_vm_fault(&p->vm,p->tables.root.entries,0,address&~(PAGE_SIZE-1),true,UINT32_MAX)!=USER_VM_FAULT_OK) {
        return false;
    }
    if (!user_vm_lookup(&p->vm,address,&page) || page.kind!=USER_PAGE_RW) { return false; }
    proc_copy((void *)(uintptr_t)page.physical,&value,sizeof(value));return true;
}

static bool link_symbol(void *context,const char *name,uint64_t *value)
{
    const struct link_job *job=context;
    for (unsigned i=0;i<job->count;++i) {
        const struct link_object *m=&job->module[i];
        if (app_elf_symbol(m->image,&m->plan,&m->dynamic,name,value)) { return true; }
    }
    return false;
}

static bool link_store(void *context,uint64_t address,uint64_t value)
{ return relocation_store(((struct link_job *)context)->process,address,value); }

static bool object_name(const char *name)
{
    if (!name || !*name || *name=='.' || proc_length(name)>RAMFS_NAME_MAX) { return false; }
    for (const char *s=name;*s;++s) {
        char ch=*s;
        if ((ch<'a' || ch>'z') && (ch<'A' || ch>'Z') &&
            (ch<'0' || ch>'9') && ch!='.' && ch!='-' && ch!='_') { return false; }
    }
    return true;
}

static bool link_path(const struct process *p,const char *name,bool library,bool installed,char path[RAMFS_PATH_MAX])
{
    const char *const roots[]={"/boot/lib/","/boot/","/data/lib/"};
    for (unsigned i=library ? 0 : 1;i<(library && installed ? 3u : 2u);++i) {
        char requested[RAMFS_PATH_MAX];
        size_t prefix=proc_length(roots[i]);
        proc_copy(requested,roots[i],prefix);
        proc_copy(requested+prefix,name,proc_length(name)+1);
        bool directory;
        enum fs_result result=vfs_resolve_in(process_root(p),"/",requested,path,&directory,true);
        if (result==FS_NOT_FOUND) { continue; }
        /* A namespace or symlink must not redirect executable dependencies
         * out of the volume selected by the search. */
        return result==FS_OK && !directory && proc_ancestor(i==2 ? "/data/lib" : "/boot",path);
    }
    return false;
}

static bool open_link_object(struct process *p,struct link_object *module,const char *name,uint64_t bias,
                             bool library,bool installed,const char *program)
{
    char path[RAMFS_PATH_MAX];
    unsigned pin=0;
    enum fs_result selected=library ? package_library(program,name,path,&pin) : FS_NOT_FOUND;
    if (selected==FS_NOT_FOUND) {
        if (!link_path(p,name,library,installed,path)) { return false; }
    } else if (selected!=FS_OK) { return false; }
    if (pin) {
        unsigned i=0;
        while (i<PACKAGE_LINK_PINS && p->package_pins[i]) { ++i; }
        if (i==PACKAGE_LINK_PINS) { package_link_release(pin);return false; }
        p->package_pins[i]=pin;
    }
    uint64_t handle;
    enum fs_result result=kfile_open(UINT64_MAX-1,"/",path,KFILE_READ,&handle);
    if (result!=FS_OK) { return false; }
    uint32_t bytes=0;size_t got=0;
    result=vfs_file_size(path,&bytes);
    if (result==FS_OK && bytes>=64 && bytes<=APP_ELF_MAX_BYTES+APP_ELF_SIGNATURE_BYTES) { module->image=kvmalloc(bytes); }
    bool read=module->image && kfile_read(UINT64_MAX-1,handle,module->image,bytes,&got)==FS_OK && got==bytes;
    (void)kfile_close(UINT64_MAX-1,handle);
    size_t payload;
    if (!read) { return false; }
    if (!app_elf_authenticate(module->image,bytes,&payload,module->digest,&module->verified)) {
        audit_record(UOS_AUDIT_SIGNATURE,0,p->uid,(uint64_t)library);
        console_write("ELF dependency signature refused: ");console_write(name);console_write("\n");
        return false;
    }
    if (app_elf_plan_at(module->image,payload,bias,library,&module->plan)!=APP_ELF_OK ||
        !module->plan.bias || module->plan.interpreter_bytes ||
        !app_elf_dynamic(module->image,&module->plan,&module->dynamic)) { return false; }
    for (unsigned i=0;i<module->plan.count;++i) {
        if (!user_vm_load_segment(&p->vm,p->tables.root.entries,&module->plan.segments[i],module->image,true)) {
            return false;
        }
    }
    proc_copy(module->name,name,proc_length(name)+1);
    return true;
}

static bool dynamic_link(struct process *p,const unsigned char *image,const struct app_image_plan *plan,
                         const struct app_elf_dynamic *dynamic,const char *program,uint64_t *entry)
{
    static const char interpreter[]="/boot/LD-OUROS.SO";
    if (plan->interpreter_bytes!=sizeof(interpreter)) { return false; }
    for (unsigned i=0;i<sizeof(interpreter);++i) {
        if ((unsigned char)interpreter[i]!=image[plan->interpreter+i]) { return false; }
    }
    struct link_job job={.process=p};
    struct link_object loader={0};
    struct app_elf_dynamic needed=*dynamic;
    const unsigned char *request_image=image;
    const struct app_image_plan *request_plan=plan;
    uint64_t high=plan->end;
    bool good=false;
    for (unsigned parent=0;;++parent) {
        for (unsigned i=0;i<needed.needed_count;++i) {
            const char *name=app_elf_string(request_image,request_plan,&needed,needed.needed[i]);
            if (!object_name(name)) { goto done; }
            bool seen=false;
            for (unsigned j=0;j<job.count;++j) {
                const char *a=name,*b=job.module[j].name;
                while (*a && *a==*b) { ++a;++b; }
                if (*a==*b) { seen=true;break; }
            }
            if (seen) { continue; }
            if (job.count==LINK_OBJECTS) { goto done; }
            struct link_object *module=&job.module[job.count++];
            if (!open_link_object(p,module,name,high,true,proc_ancestor("/data",program),program)) { goto done; }
            high=module->plan.end;
        }
        if (parent>=job.count) { break; }
        const struct link_object *source=&job.module[parent];
        request_image=source->image;request_plan=&source->plan;needed=source->dynamic;
    }
    if (!open_link_object(p,&loader,interpreter+6,high,false,false,program) || loader.dynamic.needed_count) { goto done; }
    for (unsigned i=0;i<job.count;++i) {
        const struct link_object *m=&job.module[i];
        if (!app_elf_relocate(m->image,&m->plan,&m->dynamic,link_symbol,link_store,&job)) { goto done; }
    }
    if (!app_elf_relocate(image,plan,dynamic,link_symbol,link_store,&job) ||
        !app_elf_relocate(loader.image,&loader.plan,&loader.dynamic,link_symbol,link_store,&job)) { goto done; }
    for (unsigned i=0;i<job.count;++i) {
        const struct link_object *module=&job.module[i];
        attest_elf(module->name,module->digest,module->verified);
    }
    attest_elf(loader.name,loader.digest,loader.verified);
    *entry=loader.plan.entry;good=true;
done:
    for (unsigned i=0;i<job.count;++i) { (void)kfree(job.module[i].image); }
    (void)kfree(loader.image);
    return good;
}

static bool load_at(struct process *p,const char *path,const char *cwd,const struct app_args *args,const struct app_environment *env,uint64_t owner)
{
    /* Keep process owners clear of the reserved kernel file-owner IDs. */
    if (!owner && proc_pid_sequence>=(1ULL<<60)-1) { return false; }
    p->owner=owner ? owner : (1ULL<<63)|++proc_pid_sequence;p->status=UNUSED;p->parent=p->wait_child=SERVICE_SLOT_BASE;
    uint64_t h=0;uint32_t bytes=0;size_t n=0;
    unsigned char *image=process_io.elf;
    char absolute[RAMFS_PATH_MAX];bool directory;
    enum fs_result r=vfs_resolve_in(process_root(p),cwd,path,absolute,&directory,true);
    if (r==FS_OK && directory) { r=FS_IS_DIR; }
    if (r==FS_OK) { r=kfile_open(UINT64_MAX-1,"/",absolute,KFILE_READ,&h); }
    if (r==FS_OK) { r=vfs_file_size(absolute,&bytes); }
    if (r==FS_OK && bytes>APP_ELF_MAX_BYTES+APP_ELF_SIGNATURE_BYTES) { r=FS_FILE_TOO_LARGE; }
    if (r==FS_OK && bytes>sizeof(process_io.elf)) {
        image=kvmalloc(bytes);
        if (!image) { r=FS_NO_MEMORY; }
    }
    if (r==FS_OK) { r=kfile_read(UINT64_MAX-1,h,image,bytes,&n);if (r==FS_OK && n!=bytes) { r=FS_IO; } }
    if (h) { (void)kfile_close(UINT64_MAX-1,h); }
    if (r!=FS_OK) {
        if (image!=process_io.elf) { (void)kfree(image); }
        console_write("App load failed: ");console_write(ramfs_error(r));console_write(": ");
        for (const unsigned char *s=(const unsigned char *)path;*s;++s) { console_putc(*s>=32 && *s<127 ? (char)*s : '.'); }
        console_write("\n");return false;
    }
    size_t payload;
    unsigned char digest[32];
    bool verified;
    if (!app_elf_authenticate(image,bytes,&payload,digest,&verified)) {
        audit_record(UOS_AUDIT_SIGNATURE,0,p->uid,0);
        console_write("ELF signature refused.\n");
        if (image!=process_io.elf) { (void)kfree(image); }
        return false;
    }
    bytes=(uint32_t)payload;
    struct app_image_plan plan;
    uint64_t bias=0;
    p->stack_top=USER_STACK_TOP;
    if (app_elf_pie(image,bytes)) {
        uint64_t entropy;
        if (!proc_image_entropy(&entropy)) {
            console_write("App load refused: PIE needs platform entropy.\n");
            if (image!=process_io.elf) { (void)kfree(image); }
            return false;
        }
        bias=APP_LARGE_BASE+(entropy%USER_ASLR_SLOTS)*PAGE_SIZE;
        p->heap.base=USER_HEAP_ASLR_BASE+((entropy>>8)%USER_ASLR_SLOTS)*PAGE_SIZE;
        p->stack_top=USER_STACK_ASLR_BASE+(USER_STACK_PAGES+((entropy>>16)%USER_ASLR_SLOTS))*PAGE_SIZE;
    }
    enum app_elf_result er=app_elf_plan_at(image,bytes,bias,false,&plan);
    if (er!=APP_ELF_OK) { console_write("ELF rejected: ");console_write(app_elf_error(er));console_write("\n"); }
    struct app_elf_dynamic dynamic;
    uint64_t entry=er==APP_ELF_OK ? plan.entry : 0;
    bool loaded=er==APP_ELF_OK && (!p->debug_child || !plan.interpreter_bytes) &&
        app_elf_dynamic(image,&plan,&dynamic) && load_segments(p,&plan,image,!p->debug_child && proc_ancestor("/boot",absolute));
    if (loaded) {
        loaded=plan.interpreter_bytes ? dynamic_link(p,image,&plan,&dynamic,absolute,&entry) :
            !dynamic.needed_count && app_elf_relocate(image,&plan,&dynamic,NULL,relocation_store,p);
        if (!loaded) { console_write("ELF rejected: dynamic linking failed.\n"); }
    }
    if (image!=process_io.elf) { (void)kfree(image); }
    if (!loaded) { return false; }
    attest_elf(absolute,digest,verified);
    proc_copy(p->image_sha256,digest,sizeof(p->image_sha256));
    proc_allocate_asid(p);
    p->context=(struct exception_frame){.elr=entry,.spsr=0x340};
    if (plan.interpreter_bytes) { p->context.x[0]=plan.entry; }
    /* A new image never inherits FP/SIMD contents from an earlier occupant. */
    p->fp_used=false;proc_zero(&p->fp,sizeof(p->fp));
    p->stack_low=p->stack_top-USER_STACK_INITIAL_PAGES*PAGE_SIZE;p->sp=p->stack_top-16;p->status=READY;
    p->symbol_bias=plan.bias;
    p->quantum_ticks=UOS_SCHED_NORMAL;p->permissions=UOS_POLICY_ALL;
    p->numbered[0].kind=FD_INPUT;p->numbered[1].kind=FD_OUTPUT;p->numbered[2].kind=FD_CONSOLE;
    size_t i=0;do { p->path[i]=absolute[i]; } while (absolute[i++]);
    proc_copy(p->cwd,cwd,proc_length(cwd)+1);
    if (args) { p->args=*args; }
    else { p->args.count=1;p->args.used=(unsigned)proc_length(absolute)+1;proc_copy(p->args.bytes,absolute,p->args.used); }
    if (env) { p->environment=*env; }else { app_env_init(&p->environment); }
    return true;
}

static int64_t load(struct process *p,const char *path,const char *cwd,const struct app_args *args,const struct app_environment *env)
{
    if (!load_at(p,path,cwd,args,env,0)) { return UOS_ERROR; }
    if (!proc_charge_image(p,p->map_count,&p->tables)) {
        p->status=UNUSED;
        console_write("App load refused: process page budget exhausted.\n");
        return UOS_ENOMEM;
    }
    return 0;
}

struct uos_fault_info proc_stop_info(const struct process *p)
{
    struct uos_fault_info out={.pid=process_pid(p),.code=(uint32_t)p->code,.signal=p->stop_signal};
    switch (p->status) {
    case EXITED:out.reason=UOS_STOP_EXIT;break;
    case TIMED_OUT:out.reason=UOS_STOP_TIMEOUT;break;
    case CANCELLED:out.reason=UOS_STOP_SIGNAL;break;
    case OOM_KILLED:out.reason=UOS_STOP_OOM;break;
    case FAULTED:
        out.reason=p->has_exception ? UOS_STOP_FAULT : UOS_STOP_KERNEL;
        if (p->has_exception) {
            unsigned ec=(unsigned)(p->esr>>26);
            out.pc=p->pc;out.esr=p->esr;
            if ((ec==0x20 || ec==0x24) && !(p->esr&(1ULL<<10))) {
                out.flags=UOS_FAULT_FAR_VALID;out.far=p->far;
            }
        }
        break;
    default:break;
    }
    return out;
}

static struct uos_process_event describe_event(const struct process *p,unsigned event)
{
    bool service=proc_foreground_slot(p)==SERVICE_SLOT_BASE;
    uint64_t parent=p->parent<proc_total ? process_pid(proc_task_at(p->parent)) : 0;
    unsigned role=service ? UOS_PROCESS_ROLE_SERVICE : p->thread_stack ? UOS_PROCESS_ROLE_THREAD :
                  p->pipe_stage ? UOS_PROCESS_ROLE_PIPE :
                  parent ? UOS_PROCESS_ROLE_CHILD : UOS_PROCESS_ROLE_ROOT;
    struct uos_fault_info stop=proc_stop_info(p);
    return (struct uos_process_event){
        .uptime_ms=proc_ticks_ms(cpu_uptime_ticks(),timer_frequency()),.pid=stop.pid,.ppid=parent,
        .event=event,.role=role,.reason=stop.reason,.code=stop.code,.signal=stop.signal
    };
}

static void record_event(const struct process *p,unsigned kind,unsigned flags)
{
    struct uos_process_event event=describe_event(p,kind);
    event.flags=flags;
    process_event_append(event.role==UOS_PROCESS_ROLE_SERVICE ? 0 : proc_epoch,event);
    proc_inventory_dirty=true;
}

void proc_stop_process(struct process *p,enum status status,int code,unsigned signal)
{
    deadline_remove(&p->wake);
    proc_set_status(p,status);
    proc_pi_cleanup(p);
    p->code=code;
    p->stop_signal=signal;
    keyring_drop(p->owner);
    user_timers_close_owner(p->owner);
    record_event(p,UOS_PROCESS_EVENT_STOP,0);
    if (p->owner && proc_pid_namespace(p)==p->owner) {
        for (struct process *child=proc_tasks;child;child=child->next) {
            if (child!=p && proc_live(child) && proc_visible_pid(p,child)) {
                proc_stop_process(child,CANCELLED,143,UOS_SIGTERM);
            }
        }
    }
}

bool proc_reap_process(struct process *p)
{
    if (p->oom_reaped) { return p->code==137; }
    bool clean=proc_release(p);
    record_event(p,UOS_PROCESS_EVENT_REAP,clean ? 0 : UOS_PROCESS_EVENT_CLEANUP_FAILED);
    return clean;
}

static int collect_record(struct process *child)
{
    if (proc_active(child)) { proc_stop_process(child,CANCELLED,130,UOS_SIGINT); }
    unsigned slot=proc_foreground_slot(child);
    int code=child->code;
    if (!proc_reap_process(child)) { proc_child_cleanup_failed=true;code=126; }
    if (!proc_free_task(slot)) { proc_child_cleanup_failed=true;code=126; }
    ++proc_children_reaped;proc_child_last_code=code;return code;
}

int proc_collect_child(struct process *root)
{
    if (proc_active(root)) { proc_stop_process(root,CANCELLED,130,UOS_SIGINT); }
    if (proc_channel.proc_active) {
        struct process *parent=proc_task_at(proc_channel.parent);
        if (proc_in_job(parent,root)) {
            if (proc_live(parent)) { proc_stop_process(parent,CANCELLED,130,UOS_SIGINT); }
            proc_pipeline_refresh();
        }
    }
    /* Drain leaves while their parents still hold the address spaces.
     * The depth of the process tree does not consume kernel stack. */
    for (;;) {
        struct process *leaf=root;
        for (;;) {
            struct process *next=proc_tasks;
            while (next && !proc_is_child(leaf->slot,next)) { next=next->next; }
            if (!next) { break; }
            leaf=next;
        }
        if (leaf==root) { return collect_record(leaf); }
        (void)collect_record(leaf);
    }
}

static int64_t collect_waitpid(struct process *p,struct process *child,uint64_t address)
{
    if (address && !proc_user_range(p,address,sizeof(int),true)) { return UOS_EFAULT; }
    uint64_t pid=proc_visible_pid(p,child);
    unsigned signal=child->stop_signal;
    if (child->status==FAULTED) { signal=11; }
    int code=proc_collect_child(child);
    int status=signal ? (int)signal : (code&255)<<8;
    if (address) { proc_user_copy(p,address,&status,sizeof(status),true); }
    return (int64_t)pid;
}

int64_t proc_posix_wait(struct process *p,uint64_t pid,uint64_t status,uint64_t options)
{
    if (options>UOS_WNOHANG || (!pid || (pid>INT64_MAX && pid!=UINT64_MAX))) { return UOS_ERROR; }
    if (status && !proc_user_range(p,status,sizeof(int),true)) { return UOS_EFAULT; }
    struct process *chosen=NULL;
    if (pid==UINT64_MAX) {
        for (struct process *child=proc_tasks;child;child=child->next) {
            if (!proc_is_child(p->slot,child) || child->thread_stack || child->pipe_stage) { continue; }
            if (!proc_live(child)) { return collect_waitpid(p,child,status); }
            chosen=child;
        }
    } else { chosen=proc_child_of(p,pid); }
    if (!chosen || chosen->pipe_stage) { return UOS_ECHILD; }
    if (!proc_live(chosen)) { return collect_waitpid(p,chosen,status); }
    if (options&UOS_WNOHANG) { return 0; }
    p->wait_child=pid==UINT64_MAX ? NO_TASK : chosen->slot;
    p->wait_status_address=status;p->wait_posix=true;proc_set_status(p,CHILD_WAIT);
    return 0;
}

/* Called only with the kernel root active. Never clear/free active user tables. */
void proc_children_refresh(void)
{
    for (unsigned i=0;i<proc_total;++i) {
        struct process *child=proc_task_at(i);
        if (!child) { continue; }
        unsigned owner=child->parent;
        if (child->status==UNUSED || owner>=proc_total || child->pipe_stage) { continue; }
        struct process *p=proc_task_at(owner);
        if (!proc_live(p)) {
            (void)proc_collect_child(child);
        } else if (p->status==CHILD_WAIT && p->wait_posix && !proc_live(child) && !child->thread_stack &&
                   (p->wait_child==i || p->wait_child==NO_TASK)) {
            bool owned_terminal=proc_terminal_owner_on(p->vt)==i;
            p->context.x[0]=(uint64_t)collect_waitpid(p,child,p->wait_status_address);
            p->wait_posix=false;p->wait_status_address=0;p->wait_child=SERVICE_SLOT_BASE;
            proc_set_status(p,READY);
            if (owned_terminal) { proc_input_clear_on(p->vt); }
        } else if (p->status==(child->thread_stack ? THREAD_JOIN : CHILD_WAIT) &&
                   p->wait_child==i && !proc_live(child)) {
            bool owned_terminal=proc_terminal_owner_on(p->vt)==i;
            p->context.x[0]=(uint64_t)proc_collect_child(child);
            p->wait_child=SERVICE_SLOT_BASE;proc_set_status(p,READY);
            if (owned_terminal) { proc_input_clear_on(p->vt); }
        }
    }
}

static struct supervised_service *service_find(const char *name)
{
    for (struct supervised_service *s=proc_services;s;s=s->next) {
        const char *a=s->name,*b=name;
        while (*a && *a==*b) { ++a;++b; }
        if (*a==*b) { return s; }
    }
    return NULL;
}

bool process_service_uses_path(const char *path)
{
    for (const struct supervised_service *s=proc_services;s;s=s->next) {
        const char *program=s->task ? s->task->path : s->args.bytes;
        if (*program && proc_ancestor(path,program)) { return true; }
    }
    return false;
}

bool process_service_configured(const char *name)
{
    return service_find(name)!=NULL;
}

static bool service_dependency_live(const char *name)
{
    if (!name || !*name) { return true; }
    const struct supervised_service *s=service_find(name);
    return s && s->enabled && proc_live(s->task);
}

static void service_return_pages(struct supervised_service *s,uint64_t physical)
{
    if (!page_free_run(physical,PROCESS_CONTEXT_PAGES)) { s->cleanup_failed=true; }
}

static void service_release(struct supervised_service *s,bool published)
{
    struct process *p=s->task;
    struct uos_process_event event=describe_event(p,UOS_PROCESS_EVENT_REAP);
    bool clean=proc_release(p);
    proc_drop_group(p->group);
    s->task=NULL;
    proc_zero(p,PROCESS_CONTEXT_PAGES*PAGE_SIZE);
    clean=page_free_run((uintptr_t)p,PROCESS_CONTEXT_PAGES) && clean;
    if (!clean) { s->cleanup_failed=true;event.flags=UOS_PROCESS_EVENT_CLEANUP_FAILED; }
    if (published) { process_event_append(0,event); }
}

static bool service_load(struct supervised_service *s)
{
    if (s->uid && !accounts_uid_enabled(s->uid)) { goto failed; }
    char sandbox[RAMFS_PATH_MAX];
    bool directory;
    if (s->sandbox_root[0] &&
        (vfs_resolve("/",s->sandbox_root,sandbox,&directory)!=FS_OK || !directory ||
        proc_length(sandbox)!=proc_length(s->sandbox_root) ||
        !net_equal((const uint8_t *)sandbox,(const uint8_t *)s->sandbox_root,proc_length(sandbox)))) { goto failed; }
    uint64_t physical;
    if (!page_alloc_run(PROCESS_CONTEXT_PAGES,&physical)) { goto failed; }
    if (!mmu_dma_buffer(physical,PROCESS_CONTEXT_PAGES*PAGE_SIZE)) {
        service_return_pages(s,physical);
        goto failed;
    }
    s->task=(struct process *)(uintptr_t)physical;
    proc_zero(s->task,PROCESS_CONTEXT_PAGES*PAGE_SIZE);
    s->task->slot=SERVICE_SLOT_BASE+s->slot;
    s->task->last_cpu=RUN_QUEUE_CPUS;
    s->task->page_limit=s->page_limit;
    s->task->descriptor_limit=s->descriptors;
    if (s->cpu_quota_ms) {
        uint64_t hz=timer_frequency();
        struct resource_group *group=kcalloc(1,sizeof(*group));
        if (!group) { service_release(s,false);goto failed; }
        *group=(struct resource_group){.limits={s->page_limit,s->cpu_quota_ms*1000,s->cpu_period_ms*1000,0},
            .memory={.limit=s->page_limit},.period=proc_timer_deadline_ticks(s->cpu_period_ms*1000,hz),
            .quota=proc_timer_deadline_ticks(s->cpu_quota_ms*1000,hz),.start=timer_ticks(),.refs=1,.depth=1};
        s->task->group=group;
    }
    bool loaded=load(s->task,s->args.bytes,s->cwd,&s->args,NULL)==0;
    proc_zero(process_io.elf,sizeof(process_io.elf));
    if (loaded) {
        s->task->permissions=s->permissions;
        s->task->listen_binding=s->binding;
        s->task->uid=s->uid;s->task->gid=s->gid;
        if (s->uid) { s->task->file_mask=077; }
        if (s->sandbox_root[0]) {
            struct process_namespaces *ns=&s->task->namespaces;
            ns->mount=ns->network=ns->ipc=s->task->owner;
            ns->signed_sandbox=true;
            proc_assign_namespace_pids(s->task,true);
            proc_copy(ns->root,sandbox,proc_length(sandbox)+1);
            proc_copy(s->task->cwd,sandbox,proc_length(sandbox)+1);
            proc_copy(ns->sandbox_peer,s->sandbox_peer,sizeof(ns->sandbox_peer));
            ns->sandbox_interface=s->sandbox_interface;ns->sandbox_port=s->sandbox_port;
        }
        if (s->budget) { s->task->deadline=timer_ticks()+s->budget; }
        proc_set_status(s->task,READY);
        ++s->launches;
        record_event(s->task,UOS_PROCESS_EVENT_START,0);
        mmu_publish_user_code();
        return true;
    }
    service_release(s,false);
failed:
    s->last=(struct uos_fault_info){.reason=UOS_STOP_KERNEL,.code=126};
    return false;
}

static void service_collect(struct supervised_service *s)
{
    s->last=proc_stop_info(s->task);
    service_release(s,true);
}

static void service_stop_dependents(const struct supervised_service *s,bool wait)
{
    for (struct supervised_service *next=proc_services;next;next=next->next) {
        if (!next->enabled || next==s) { continue; }
        const struct supervised_service *parent=next;
        for (unsigned depth=0;depth<proc_service_extent && parent && parent->dependency[0];++depth) {
            parent=service_find(parent->dependency);
            if (parent!=s) { continue; }
            next->enabled=wait;next->dependency_wait=wait;
            if (proc_live(next->task)) { proc_stop_process(next->task,CANCELLED,143,UOS_SIGTERM); }
            if (next->task) { service_collect(next); }
            break;
        }
    }
}

static void service_disable(struct supervised_service *s)
{
    s->enabled=false;s->dependency_wait=false;s->next_run=0;
    service_stop_dependents(s,false);
    if (s->task) {
        if (proc_live(s->task)) {
            proc_stop_process(s->task,CANCELLED,143,UOS_SIGTERM);
        }
        service_collect(s);
    }
}

static bool service_restart(struct supervised_service *s)
{
    service_disable(s);
    if (s->uid && !accounts_uid_enabled(s->uid)) { return false; }
    if (!s->cleanup_failed) {
        s->retries_left=s->retry_limit;
        ++s->restarts;
        proc_service_tick=UINT64_MAX;
        if (s->interval) { s->next_run=timer_ticks();s->enabled=true; }
        else { s->enabled=service_load(s); }
    }
    return s->enabled;
}

unsigned process_revoke_uid(unsigned uid)
{
    if (!uid) { return 0; }
    uint64_t flags=irq_save();
    __asm__ volatile("mrs %0, ttbr0_el1" : "=r"(proc_kernel_root));
    unsigned revoked=0;
    for (struct supervised_service *s=proc_services;s;s=s->next) {
        if (s->uid==uid) { revoked+=proc_live(s->task);service_disable(s); }
    }
    for (struct process *p=proc_tasks;p;p=p->next) {
        if (proc_live(p) && proc_address_space(p)->uid==uid) {
            proc_stop_process(p,CANCELLED,143,UOS_SIGTERM);++revoked;
        }
    }
    irq_restore(flags);return revoked;
}

static void scheduled_service(struct supervised_service *s,uint64_t now)
{
    if (proc_live(s->task)) { return; }
    if (s->task) { service_collect(s); }
    if (!irq_timer_running() || s->cleanup_failed) { service_disable(s);return; }
    if ((int64_t)(now-s->next_run)<0) { return; }
    /* A missed interval does not generate a burst of overdue jobs. */
    s->next_run=now+s->interval;
    (void)service_load(s);
}

void proc_service_refresh(uint64_t now)
{
    if (desktop_service.pending) {
        struct supervised_service *s=service_find(desktop_service.name);
        desktop_service.result="Service unavailable";
        if (s && desktop_service.restart) {
            bool ok=irq_timer_running() && !s->cleanup_failed &&
                service_dependency_live(s->dependency) && service_restart(s);
            desktop_service.result=ok ? "Service restarted" : "Restart refused";
        } else if (s) {
            service_disable(s);
            desktop_service.result="Service stopped";
        }
        desktop_service.pending=false;
    }
    for (struct supervised_service *s=proc_services;s;s=s->next) {
        if (!s->enabled) { continue; }
        if (s->interval) { scheduled_service(s,now);continue; }
        if (s->roll_state==1) {
            if (proc_live(s->task) && tcp_publish_listener(proc_numbered_owner(s->task->owner),
                    s->roll_owner,(uint16_t)s->roll_port,proc_ticks_ms(now,timer_frequency()))) {
                s->roll_state=2;
            } else if (!proc_live(s->task) || (int64_t)(now-s->roll_deadline)>=0) {
                s->roll_state=3;
                service_disable(s);
                continue;
            }
        }
        if (!irq_timer_running()) {
            if (proc_live(s->task)) { proc_stop_process(s->task,FAULTED,126,0); }
            if (s->task) { service_collect(s); }
            s->enabled=false;
            continue;
        }
        if (!service_dependency_live(s->dependency)) {
            const struct supervised_service *parent=service_find(s->dependency);
            if (!parent || !parent->enabled) { service_disable(s); }
            continue;
        }
        if (s->dependency_wait) {
            s->dependency_wait=false;
            if (!s->cleanup_failed && service_load(s)) { ++s->restarts; }
            else { service_disable(s); }
            continue;
        }
        if (proc_live(s->task)) { continue; }
        if (s->task) {
            service_collect(s);
            service_stop_dependents(s,s->last.code && s->retries_left && !s->cleanup_failed);
            s->retry_at=proc_wait_until(250);
        }
        if (!s->last.code || !s->retries_left || s->cleanup_failed) { s->enabled=false;continue; }
        if ((int64_t)(now-s->retry_at)>=0) {
            --s->retries_left;
            ++s->restarts;
            if (!service_load(s)) { service_disable(s); }
        }
    }
}

int64_t proc_replace_image(struct process *p,uint64_t address,uint64_t path_address,uint64_t env_address,
                             struct exception_frame *f)
{
    if (proc_has_children()) { return UOS_EBUSY; }
    if (!proc_user_range(p,address,sizeof(struct app_args),false)) { return UOS_EFAULT; }
    struct app_args args;proc_user_copy(p,address,&args,sizeof(args),false);
    if (!app_args_valid(&args) || p->execs==UINT64_MAX) { return UOS_ERROR; }
    const char *path=args.bytes;
    const struct app_environment *environment=&p->environment;
    char requested[RAMFS_PATH_MAX];
    struct app_environment updated;
    if (path_address) {
        if (!proc_user_range(p,path_address,sizeof(requested),false)) { return UOS_EFAULT; }
        proc_user_copy(p,path_address,requested,sizeof(requested),false);
        size_t count=0;
        while (count<sizeof(requested) && requested[count]) { ++count; }
        if (!count || count==sizeof(requested)) { return UOS_ERROR; }
        char canonical[RAMFS_PATH_MAX];bool directory;
        enum fs_result access=vfs_resolve_in(process_root(p),p->cwd,requested,canonical,&directory,true);
        if (access!=FS_OK) { return proc_numbered_error(access); }
        struct fs_metadata mode;
        if (directory || vfs_metadata(canonical,&mode)!=FS_OK || !fs_mode_allows(&mode,0100)) { return UOS_EACCES; }
        path=requested;
        struct app_environment input={0};
        if (env_address) {
            if (!proc_user_range(p,env_address,sizeof(input),false)) { return UOS_EFAULT; }
            proc_user_copy(p,env_address,&input,sizeof(input),false);
        }
        if (input.count>APP_ENV_LIMIT) { return UOS_ERROR; }
        app_env_init(&updated);
        for (unsigned i=0;i<input.count;++i) {
            const struct app_env_entry *e=&input.entries[i];
            if (app_env_set(&updated,e->name,e->value)!=APP_ENV_OK) { return UOS_ERROR; }
        }
        environment=&updated;
    }
    struct process *staged=&process_staging;
    proc_zero(staged,sizeof(*staged));
    staged->namespaces=p->namespaces;
    staged->syscall_filter=p->syscall_filter;
    staged->next_namespace_pid=p->next_namespace_pid;
    staged->uid=p->uid;staged->gid=p->gid;
    staged->permissions=p->permissions;staged->file_mask=p->file_mask;
    /* The kernel root is active. Old pages, handles and frame remain intact
     * until every ELF byte, allocation and new table has been prepared. */
    bool loaded=load_at(staged,path,p->cwd,&args,environment,p->owner);
    proc_zero(process_io.elf,sizeof(process_io.elf));
    unsigned old_charge=p->page_charge;
    if (!loaded || !proc_resize_charge(p,proc_image_charge(staged->map_count,&staged->tables,&staged->vm))) {
        if (!proc_release_memory(staged)) { proc_child_cleanup_failed=true; }
        proc_zero(staged,sizeof(*staged));return loaded ? UOS_ENOMEM : UOS_ERROR;
    }
    staged->page_charge=p->page_charge;
    staged->group=p->group;
    staged->page_limit=p->page_limit;staged->descriptor_limit=p->descriptor_limit;
    staged->parent=p->parent;staged->deadline=p->deadline;staged->permissions=p->permissions;staged->file_mask=p->file_mask;
    staged->vt=p->vt;staged->tty_flags_xor=p->tty_flags_xor;staged->uid=p->uid;staged->gid=p->gid;
    staged->slot=p->slot;staged->last_cpu=p->last_cpu;
    staged->next=p->next;
    staged->ready_link=p->ready_link;
    staged->terminal_idle=p->terminal_idle;
    if (!proc_budget_seconds && p==proc_task_at(0) && !p->execs) {
        staged->deadline=timer_ticks()+timer_frequency()*30;
    }
    staged->io_failed=p->io_failed;
    staged->pipe_stage=p->pipe_stage;
    staged->calls=p->calls;staged->dispatches=p->dispatches;
    staged->quantum_ticks=p->quantum_ticks;staged->slice_left=p->slice_left;
    proc_inherit_cpu_policy(staged,p);staged->edf=p->edf;staged->edf_rejoin=p->edf_rejoin;staged->visited=p->visited;
    staged->user_ticks=p->user_ticks;staged->ready_ticks=p->ready_ticks;
    staged->user_tick_remainder=p->user_tick_remainder;staged->ready_tick_remainder=p->ready_tick_remainder;
    staged->sleeps=p->sleeps;staged->wakes=p->wakes;staged->lines=p->lines;staged->execs=p->execs+1;
    staged->heap.peak=p->heap.peak;staged->heap.allocations=p->heap.allocations;staged->heap.free_calls=p->heap.free_calls;
    staged->pressure=p->pressure;
    /* No fallible load operation remains. An allocator corruption during
     * teardown is contained as a process fault, never a return to freed code. */
    proc_pi_revoke(p,0,UINT64_MAX);
    if (!proc_release_memory(p)) {
        (void)proc_resize_charge(p,old_charge);
        proc_child_cleanup_failed=true;proc_stop_process(p,FAULTED,126,0);
        (void)proc_release_memory(staged);proc_zero(staged,sizeof(*staged));return UOS_ERROR;
    }
    deadline_remove(&p->wake);
    proc_poll_close(p);
    (void)kfree(p->signals);
    p->signals=NULL;
    proc_close_sockets(p->owner);
    proc_ipc_discard(p);
    if (!proc_release_vm(p)) { proc_child_cleanup_failed=true; }
    for (unsigned i=0;i<UOS_NUMBERED_FD_MAX;++i) {
        struct numbered_fd fd=p->numbered[i];
        if ((fd.flags&UOS_CLOEXEC) || proc_numbered_ipc(fd.kind) ||
            (!(fd.flags&(NUMBERED_PIPE|NUMBERED_INHERIT|NUMBERED_PTY)) &&
             (proc_numbered_socket(fd.kind) || fd.kind==FD_TIMER || fd.kind==FD_LOCAL))) {
            proc_numbered_close(p,i);
        }
    }
    proc_copy(staged->numbered,p->numbered,sizeof(p->numbered));
    proc_copy(staged->fd_generation,p->fd_generation,sizeof(staged->fd_generation));
    staged->stdin_handle=p->stdin_handle;staged->stdout_handle=p->stdout_handle;
    (void)kfile_close_on_exec(p->owner);
    fuse_cancel(proc_numbered_owner(p->owner));
    fb_desktop_canvas_release(p->owner);
    fb_desktop_canvas_release(proc_numbered_owner(p->owner));
    user_timers_close_owner(p->owner);
    keyring_drop(p->owner);
    proc_fp_forget(p);
    proc_copy(p,staged,sizeof(*p));proc_zero(staged,sizeof(*staged));
    if (p->asid) { proc_asid_owners[p->asid]=p; }
    record_event(p,UOS_PROCESS_EVENT_EXEC,0);
    mmu_publish_user_code();
    proc_restore_user_registers(p->sp,p->thread_pointer);*f=p->context;return 0;
}

int64_t proc_fork_process(struct process *p,const struct exception_frame *f,unsigned ns_flags,const char *root)
{
    if (proc_current>=SERVICE_SLOT_BASE || !(p->permissions&UOS_ALLOW_SPAWN)) { return UOS_EACCES; }
    if (p->pipe_stage || p->heap.failed || proc_thread_count(p) || (ns_flags && user_vm_external(&p->vm))) { return UOS_EBUSY; }
    for (unsigned i=0;i<USER_VM_REGIONS;++i) {
        const struct vm_region *r=&proc_regions[i];
        if (r->creator==p->owner || (r->peer==p->owner && r->peer_mapped)) { return UOS_EBUSY; }
    }
    unsigned children=0;
    for (unsigned i=0;i<proc_total;++i) { children+=proc_is_child(proc_current,proc_task_at(i)); }
    unsigned slot=proc_free_foreground_slot();
    if (children>=UOS_JOB_MAX || slot==NO_TASK || proc_pid_sequence>=(1ULL<<60)-1) { return UOS_ENOSPC; }
    struct process *child=proc_allocate_task(slot);
    if (!child) { return UOS_ENOMEM; }
    child->owner=(1ULL<<63)|++proc_pid_sequence;
    child->lazy_elf=p->lazy_elf;
    for (struct legacy_elf *s=child->lazy_elf;s;s=s->next) { ++s->refs; }
    proc_inherit_group(child,p);
    child->namespaces=p->namespaces;
    child->syscall_filter=p->syscall_filter;
    enum fs_result fs=FS_OK;
    if (!ns_flags) {
        fs=kfile_clone_owner(p->owner,child->owner);
        if (fs==FS_OK) { fs=kfile_clone_owner(proc_numbered_owner(p->owner),proc_numbered_owner(child->owner)); }
    }
    int64_t error=fs==FS_OK ? UOS_ENOMEM : proc_numbered_error(fs);
    if (fs!=FS_OK) { goto fail; }
    child->blocked_signals=p->blocked_signals;
    if (p->signals) {
        child->signals=kmalloc(sizeof(*child->signals));
        if (!child->signals) { goto fail; }
        *child->signals=*p->signals;
    }
    bool protect_parent=false;
    for (unsigned i=0;i<p->map_count;++i) {
        struct user_mapping map=p->maps[i];
        if (!proc_retain_mapping(&map)) { goto fail; }
        if (map.kind==USER_PAGE_RW) { protect_parent=true;map.kind=USER_PAGE_COW; }
        child->maps[child->map_count++]=map;
    }
    proc_allocate_asid(child);
    enum user_mmu_result built=user_mmu_build(&child->tables,(const uint64_t *)(uintptr_t)proc_kernel_root,
        child->maps,child->map_count,p->tables.writeback,&proc_table_ops);
    if (built==USER_MMU_RELEASE) { proc_child_cleanup_failed=true; }
    if (built!=USER_MMU_OK) { goto fail; }
    unsigned charge=proc_image_charge(child->map_count,&child->tables,&p->vm);
    if (!proc_resize_charge(child,charge) ||
        !user_vm_clone(&child->vm,child->tables.root.entries,&p->vm)) { goto fail; }
    for (unsigned i=0;i<PACKAGE_LINK_PINS && p->package_pins[i];++i) {
        if (!package_link_retain(p->package_pins[i])) { goto fail; }
        child->package_pins[i]=p->package_pins[i];
    }
    /* Only the parent owns its pending events, ports and network objects. */
    for (unsigned i=0;!ns_flags && i<UOS_NUMBERED_FD_MAX;++i) {
        struct numbered_fd fd=p->numbered[i];
        if (fd.kind==FD_LOCAL) {
            if (!local_socket_retain(fd.token)) { goto fail; }
            child->numbered[i]=fd;
        } else if (fd.object) {
            if (!proc_fd_reference_get(fd.object)) { goto fail; }
            child->numbered[i]=fd;
        } else if (fd.kind==FD_FILE || fd.kind==FD_INPUT || fd.kind==FD_OUTPUT || fd.kind==FD_CONSOLE) {
            child->numbered[i]=fd;
        }
    }
    /* All child references are retained before write-protecting the parent. */
    if (protect_parent) {
        if (!proc_heap_publish(p,child->maps,child->map_count)) { goto fail; }
        proc_copy(p->maps,child->maps,child->map_count*sizeof(child->maps[0]));
    }
    child->listen_binding=p->listen_binding;
    child->heap=p->heap;child->permissions=p->permissions;child->quantum_ticks=p->quantum_ticks;child->file_mask=p->file_mask;
    proc_inherit_cpu_policy(child,p);
    child->uid=p->uid;child->gid=p->gid;
    child->args=p->args;child->environment=p->environment;
    proc_copy(child->cwd,p->cwd,proc_length(p->cwd)+1);proc_copy(child->path,p->path,proc_length(p->path)+1);
    proc_copy(child->image_sha256,p->image_sha256,sizeof(child->image_sha256));
    if (!ns_flags) {
        child->stdin_handle=p->stdin_handle;child->stdout_handle=p->stdout_handle;
    } else {
        child->numbered[0].kind=FD_INPUT;child->numbered[1].kind=FD_OUTPUT;child->numbered[2].kind=FD_CONSOLE;
        child->namespaces.ipc=child->owner;
        if (ns_flags&UOS_CLONE_NEWNS) {
            child->namespaces.mount=child->owner;
            proc_copy(child->namespaces.root,root,proc_length(root)+1);proc_copy(child->cwd,root,proc_length(root)+1);
        }
        if (ns_flags&UOS_CLONE_NEWNET) {
            child->namespaces.network=child->owner;
            child->permissions&=~UOS_ALLOW_NETWORK;
        }
    }
    child->symbol_bias=p->symbol_bias;
    child->parent=proc_current;child->wait_child=SERVICE_SLOT_BASE;child->vt=p->vt;child->tty_flags_xor=p->tty_flags_xor;
    child->deadline=p->deadline ? p->deadline : proc_wait_until(30000);
    child->sp=p->sp;child->stack_low=p->stack_low;child->stack_top=p->stack_top;child->thread_pointer=p->thread_pointer;
    child->context=*f;child->context.x[0]=0;
    if (proc_fp_hw==p) { fp_save(&p->fp);++proc_fp_saves; }
    child->fp_used=p->fp_used;
    if (p->fp_used) { child->fp=p->fp; }
    user_vm_cow_parent(&p->vm,p->asid);
    proc_assign_namespace_pids(child,(ns_flags&UOS_CLONE_NEWPID)!=0);
    proc_set_status(child,READY);
    if (slot>=proc_total) { proc_total=slot+1; }
    ++proc_children_spawned;++proc_forks;
    record_event(child,UOS_PROCESS_EVENT_START,0);
    return (int64_t)proc_visible_pid(p,child);
fail:
    if (!user_vm_destroy(&child->vm,false)) { proc_child_cleanup_failed=true; }
    if (!proc_release(child)) { proc_child_cleanup_failed=true; }
    if (!proc_free_task(slot)) { proc_child_cleanup_failed=true; }
    return error;
}

int64_t proc_clone_namespaces(struct process *p,const struct exception_frame *f)
{
    const unsigned supported=UOS_CLONE_NEWPID|UOS_CLONE_NEWNS|UOS_CLONE_NEWNET;
    uint64_t flags=f->x[4],bytes=f->x[1];
    if (!flags || (flags&~(uint64_t)supported) || f->x[2] || f->x[3] || f->x[5]) { return UOS_ERROR; }
    if ((flags&UOS_CLONE_NEWPID) && p->namespaces.depth==PID_NAMESPACE_DEPTH) { return UOS_ENOSPC; }
    char root[RAMFS_PATH_MAX];
    if (flags&UOS_CLONE_NEWNS) {
        if (!bytes || bytes>=RAMFS_PATH_MAX) { return UOS_ERROR; }
        if (!proc_user_range(p,f->x[0],(size_t)bytes,false)) { return UOS_EFAULT; }
        char requested[RAMFS_PATH_MAX];
        proc_user_copy(p,f->x[0],requested,(size_t)bytes,false);requested[bytes]=0;
        if (proc_length(requested)!=bytes) { return UOS_ERROR; }
        enum fs_result result=proc_namespace_root(p,requested,root);
        if (result!=FS_OK) { return proc_numbered_error(result); }
    } else if (bytes || f->x[0]) { return UOS_ERROR; }
    return proc_fork_process(p,f,(unsigned)flags,root);
}

static int64_t streams_copy(struct process *p,uint64_t address,struct uos_stdio *io,char *output,bool append,unsigned permissions)
{
    if (!proc_user_range(p,address,sizeof(*io),false)) { return UOS_EFAULT; }
    proc_user_copy(p,address,io,sizeof(*io),false);
    unsigned in=0,out=0;while (in<sizeof(io->input) && io->input[in]) { ++in; }while (out<sizeof(io->output) && io->output[out]) { ++out; }
    if (in==sizeof(io->input) || out==sizeof(io->output) || (append && !out)) { return UOS_ERROR; }
    if (out && !(permissions&UOS_ALLOW_FILE_WRITE)) { return UOS_EACCES; }
    bool dir;
    const char *root=process_root(p);
    if (out && (io->output[out-1]=='/' ||
        (!append && vfs_resolve_in(root,p->cwd,io->output,output,&dir,true)!=FS_NOT_FOUND) ||
        vfs_prepare_in(root,p->cwd,io->output,output)!=FS_OK)) { return UOS_ERROR; }
    return 0;
}

static bool inherit_stream(struct process *from,struct process *to,bool input)
{
    unsigned slot=input ? 0 : 1;
    uint64_t handle=input ? from->stdin_handle : from->stdout_handle;
    uint64_t *target=input ? &to->stdin_handle : &to->stdout_handle;
    struct numbered_fd fd=from->numbered[slot];
    if (!*target && fd.kind==FD_LOCAL) {
        if (!local_socket_retain(fd.token)) { return false; }
        to->numbered[slot]=fd;return true;
    }
    return !handle || *target || kfile_dup_to(from->owner,handle,to->owner,input ? KFILE_READ : KFILE_WRITE,0,target)==FS_OK;
}

int64_t proc_spawn(struct process *p,const struct exception_frame *f)
{
    uint64_t call=f->x[8],address=f->x[0],seconds=f->x[1],streams=f->x[2];
    bool limited=call==UOS_SYS_SPAWN_LIMITED;
    bool extended=limited || call==UOS_SYS_SPAWN_EX;
    uint64_t permissions=limited ? f->x[4] : p->permissions;
    if (permissions>UOS_POLICY_ALL) { return UOS_ERROR; }
    if (permissions&~(uint64_t)p->permissions) { return UOS_EACCES; }
    uint64_t flags_arg=extended ? f->x[3] : 0;
    bool inherit=(flags_arg&UOS_SPAWN_INHERIT_STREAMS)!=0;
    bool debug=(flags_arg&UOS_SPAWN_DEBUG)!=0;
    if (debug && (!extended || limited || proc_remote_dispatch || proc_service_slice || p->debug_child ||
        p->thread_stack || p->permissions!=UOS_POLICY_ALL || streams)) { return UOS_EACCES; }
    flags_arg&=~(uint64_t)(UOS_SPAWN_INHERIT_STREAMS|UOS_SPAWN_DEBUG);
    bool terminal_idle=flags_arg==UOS_SPAWN_TERMINAL_IDLE;
    if (terminal_idle) {
        if (limited || streams || !proc_terminal_can_read(p) || proc_current!=proc_terminal_owner_on(p->vt)) { return UOS_ENOTTY; }
    } else if (flags_arg>UOS_SPAWN_STDOUT_APPEND || (flags_arg && !streams)) { return UOS_ERROR; }
    bool redirected=extended ? streams!=0 : call!=UOS_SYS_SPAWN;
    bool append=call==UOS_SYS_SPAWN_APPEND || (extended && flags_arg==UOS_SPAWN_STDOUT_APPEND);
    unsigned limit=call==UOS_SYS_SPAWN_EX && !redirected ? UOS_SPAWN_TIMEOUT_MAX : 30;
    if (proc_current>=SERVICE_SLOT_BASE || p->pipe_stage || !seconds || seconds>limit) { return UOS_ERROR; }
    unsigned children=0;
    for (unsigned i=0;i<proc_total;++i) {
        const struct process *child=proc_task_at(i);
        children+=proc_is_child(proc_current,child) && !child->thread_stack;
    }
    if (children>=(extended ? UOS_JOB_MAX : 2)) { return UOS_ERROR; }
    unsigned slot=proc_free_foreground_slot();
    if (slot==NO_TASK) { return UOS_ERROR; }
    if (!proc_user_range(p,address,sizeof(struct app_args),false)) { return UOS_EFAULT; }
    struct app_args args;proc_user_copy(p,address,&args,sizeof(args),false);if (!app_args_valid(&args)) { return UOS_ERROR; }
    struct uos_stdio io={0};char output[RAMFS_PATH_MAX];
    if (redirected) {
        int64_t result=streams_copy(p,streams,&io,output,append,(unsigned)permissions);if (result) { return result; }
    }
    unsigned flags=KFILE_WRITE|KFILE_CREATE|(append ? KFILE_APPEND : KFILE_EXCL);
    struct process *child=proc_allocate_task(slot);
    if (!child) { return UOS_ENOMEM; }
    child->namespaces=p->namespaces;
    child->debug_child=debug;
    child->syscall_filter=p->syscall_filter;
    proc_inherit_group(child,p);
    int64_t result=load(child,args.bytes,p->cwd,&args,&p->environment);
    if (result ||
        (io.input[0] && kfile_open_in(child->owner,process_root(p),p->cwd,io.input,KFILE_READ,&child->stdin_handle)!=FS_OK) ||
        (io.output[0] && kfile_open(child->owner,"/",output,flags,&child->stdout_handle)!=FS_OK) ||
        (inherit && (!inherit_stream(p,child,true) || !inherit_stream(p,child,false)))) {
        if (!proc_release(child)) { proc_child_cleanup_failed=true; }
        if (!proc_free_task(slot)) { proc_child_cleanup_failed=true; }
        proc_zero(process_io.elf,sizeof(process_io.elf));return result ? result : UOS_ERROR;
    }
    proc_zero(process_io.elf,sizeof(process_io.elf));child->parent=proc_current;child->deadline=timer_ticks()+timer_frequency()*seconds;
    child->vt=p->vt;child->tty_flags_xor=p->tty_flags_xor;
    child->uid=p->uid;child->gid=p->gid;
    child->terminal_idle=terminal_idle;
    child->listen_binding=p->listen_binding;
    child->quantum_ticks=p->quantum_ticks;child->permissions=(unsigned)permissions;child->file_mask=p->file_mask;
    if (debug) {
        child->permissions&=~(unsigned)UOS_ALLOW_SPAWN;
        child->suspended_at=timer_ticks();child->debug_stop=UOS_DEBUG_ENTRY;
    }
    proc_inherit_cpu_policy(child,p);
    proc_assign_namespace_pids(child,false);
    proc_set_status(child,READY);
    if (slot>=proc_total) { proc_total=slot+1; }++proc_children_spawned;
    record_event(child,UOS_PROCESS_EVENT_START,0);
    mmu_publish_user_code();
    return (int64_t)proc_visible_pid(p,child);
}

int64_t proc_pipeline_start(struct process *p,struct exception_frame *f)
{
    bool chain=f->x[8]==UOS_SYS_PIPE_CHAIN;
    bool inherit=chain && (f->x[4]&UOS_PIPE_INHERIT_STREAMS);
    uint64_t count=chain ? f->x[1] : 2;
    if (count<2 || count>UOS_PIPE_STAGES || (chain && f->x[4]>(UOS_PIPE_APPEND|UOS_PIPE_INHERIT_STREAMS)) ||
        proc_channel.proc_active || proc_current>=SERVICE_SLOT_BASE || p->pipe_stage || (!inherit && p->parent!=SERVICE_SLOT_BASE) ||
        proc_has_children() || !f->x[2] || f->x[2]>30) { return UOS_ERROR; }
    bool append=chain ? (f->x[4]&UOS_PIPE_APPEND)!=0 : f->x[8]==UOS_SYS_PIPE_APPEND;
    if (append && !f->x[3]) { return UOS_ERROR; }
    struct app_args args[UOS_PIPE_STAGES];
    if (chain) {
        size_t bytes=(size_t)count*sizeof(args[0]);
        if (!proc_user_range(p,f->x[0],bytes,false)) { return UOS_EFAULT; }
        proc_user_copy(p,f->x[0],args,bytes,false);
    } else {
        for (unsigned i=0;i<2;++i) {
            if (!proc_user_range(p,f->x[i],sizeof(args[i]),false)) { return UOS_EFAULT; }
            proc_user_copy(p,f->x[i],&args[i],sizeof(args[i]),false);
        }
    }
    for (unsigned i=0;i<count;++i) { if (!app_args_valid(&args[i])) { return UOS_ERROR; } }
    struct uos_stdio io={0};char output[RAMFS_PATH_MAX];
    if (f->x[3]) {
        int64_t result=streams_copy(p,f->x[3],&io,output,append,p->permissions);if (result) { return result; }
    }
    unsigned flags=KFILE_WRITE|KFILE_CREATE|(append ? KFILE_APPEND : KFILE_EXCL);
    unsigned slots[UOS_PIPE_STAGES],found=0;
    for (unsigned i=0;i<SERVICE_SLOT_BASE && (!proc_foreground_limit || i<proc_foreground_limit) && found<count;++i) {
        if (!proc_task_at(i)) { slots[found++]=i; }
    }
    if (found!=count) { return UOS_ERROR; }
    unsigned prepared=0;
    int64_t error=UOS_ERROR;
    for (unsigned i=0;i<count;++i) {
        struct process *stage=proc_allocate_task(slots[i]);
        if (!stage) { error=UOS_ENOMEM;goto fail; }
        stage->namespaces=p->namespaces;
        stage->syscall_filter=p->syscall_filter;
        proc_inherit_group(stage,p);
        ++prepared;
        int64_t result=load(stage,args[i].bytes,p->cwd,&args[i],&p->environment);
        if (result) { error=result;goto fail; }
    }
    struct process *first=proc_task_at(slots[0]),*last=proc_task_at(slots[count-1]);
    if ((io.input[0] && kfile_open_in(first->owner,process_root(p),p->cwd,io.input,KFILE_READ,&first->stdin_handle)!=FS_OK) ||
        (io.output[0] && kfile_open(last->owner,"/",output,flags,&last->stdout_handle)!=FS_OK) ||
        (inherit && (!inherit_stream(p,first,true) || !inherit_stream(p,last,false)))) { goto fail; }
    uint64_t deadline=timer_ticks()+timer_frequency()*f->x[2];
    for (unsigned i=0;i<count;++i) {
        struct process *stage=proc_task_at(slots[i]);
        stage->parent=proc_current;stage->deadline=deadline;stage->pipe_stage=i+1;stage->vt=p->vt;proc_channel.slots[i]=slots[i];
        stage->quantum_ticks=p->quantum_ticks;stage->permissions=p->permissions;stage->file_mask=p->file_mask;
        proc_inherit_cpu_policy(stage,p);
        stage->uid=p->uid;stage->gid=p->gid;
        proc_assign_namespace_pids(stage,false);
        proc_set_status(stage,READY);
        record_event(stage,UOS_PROCESS_EVENT_START,0);
        if (i+1<count) { byte_pipe_init(&proc_channel.rings[i]); }
    }
    proc_zero(process_io.elf,sizeof(process_io.elf));proc_channel.proc_active=true;proc_channel.attached=true;
    proc_channel.parent=proc_current;proc_channel.count=(unsigned)count;proc_set_status(p,CHILD_WAIT);
    if (slots[count-1]>=proc_total) { proc_total=slots[count-1]+1; }
    proc_children_spawned+=count;++proc_pipe_runs;proc_input_clear_on(p->vt);
    mmu_publish_user_code();return 0;
fail:
    for (unsigned i=0;i<prepared;++i) {
        struct process *stage=proc_task_at(slots[i]);
        if (!proc_release(stage)) { proc_child_cleanup_failed=true; }
        if (!proc_free_task(slots[i])) { proc_child_cleanup_failed=true; }
    }
    proc_zero(process_io.elf,sizeof(process_io.elf));return error;
}

static bool thread_pc(const struct process *p,uint64_t address)
{
    struct user_translation translation;
    return !(address&3) && (proc_image_executable(p,address) ||
        (process_translation(p,address,&translation) && translation.kind==USER_PAGE_RX));
}

int64_t proc_thread_create(struct process *p,const struct exception_frame *f)
{
    if (p->slot>=SERVICE_SLOT_BASE || p->pipe_stage) { return UOS_EACCES; }
    if (f->x[8]==UOS_SYS_CLONE && (f->x[4]!=(UOS_CLONE_VM|UOS_CLONE_FILES|UOS_CLONE_THREAD) || f->x[5])) {
        return UOS_ERROR;
    }
    uint64_t entry=f->x[0],return_pc=f->x[3];
    if (!thread_pc(p,entry) || !thread_pc(p,return_pc)) { return UOS_EFAULT; }
    unsigned slot=proc_free_foreground_slot();
    if (slot==NO_TASK || proc_thread_count(p)>=UOS_THREADS_MAX || proc_pid_sequence>=(1ULL<<60)-1) {
        return UOS_ENOSPC;
    }
    struct process *thread=proc_allocate_task(slot);
    if (!thread) { return UOS_ENOMEM; }
    proc_inherit_group(thread,p);
    int64_t result=UOS_ENOMEM;
    if (!proc_resize_charge(thread,PROCESS_CONTEXT_PAGES)) { goto fail; }
    result=user_vm_map(&p->vm,p->tables.root.entries,0,THREAD_STACK_BYTES,0,
                       UOS_MAP_ANON|UOS_MAP_PRIVATE,p->owner,0,0,false);
    if (result<0) { goto fail; }
    uint64_t base=(uint64_t)result;
    result=user_vm_protect(&p->vm,p->asid,base+PAGE_SIZE,THREAD_STACK_BYTES-PAGE_SIZE,UOS_READ|UOS_WRITE);
    if (result) {
        if (user_vm_unmap(&p->vm,p->tables.root.entries,p->asid,base,THREAD_STACK_BYTES)) {
            proc_child_cleanup_failed=true;
        }
        goto fail;
    }
    thread->thread_stack=base;thread->parent=p->slot;thread->vt=p->vt;
    thread->owner=(1ULL<<63)|++proc_pid_sequence;
    thread->uid=p->uid;thread->gid=p->gid;
    thread->permissions=p->permissions;thread->file_mask=p->file_mask;
    thread->syscall_filter=p->syscall_filter;
    thread->namespaces=p->namespaces;thread->blocked_signals=p->blocked_signals;
    proc_copy(thread->cwd,p->cwd,sizeof(thread->cwd));
    proc_assign_namespace_pids(thread,false);
    thread->sp=base+THREAD_STACK_BYTES-16;thread->thread_pointer=f->x[2];
    thread->deadline=p->deadline;
    thread->quantum_ticks=p->quantum_ticks;
    proc_inherit_cpu_policy(thread,p);
    thread->context=(struct exception_frame){.elr=entry,.spsr=0x340};
    thread->context.x[0]=f->x[1];thread->context.x[30]=return_pc;
    proc_copy(thread->path,p->path,sizeof(thread->path));
    proc_copy(thread->image_sha256,p->image_sha256,sizeof(thread->image_sha256));
    if (slot>=proc_total) { proc_total=slot+1; }
    proc_set_status(thread,READY);
    ++proc_children_spawned;
    record_event(thread,UOS_PROCESS_EVENT_START,0);
    return (int64_t)proc_visible_pid(p,thread);
fail:
    if (!proc_resize_charge(thread,0)) { proc_child_cleanup_failed=true; }
    if (!proc_free_task(slot)) { proc_child_cleanup_failed=true; }
    return result;
}

int64_t proc_thread_cancel_wait(struct process *p,uint64_t tid)
{
    struct process *space=proc_address_space(p);
    for (struct process *peer=proc_tasks;peer;peer=peer->next) {
        if (peer==p || proc_address_space(peer)!=space || proc_visible_pid(p,peer)!=tid || !proc_live(peer)) { continue; }
        switch (peer->status) {
        case EVENT_WAIT:case POLL_WAIT:case FILE_LOCK_WAIT:case PIPE_READ_WAIT:case PIPE_WRITE_WAIT:
            if (peer->ring_pending) { peer->io_cancelled=true; }
            else { proc_wait_complete(peer,UOS_EINTR); }
            return 0;
        default:return UOS_EAGAIN;
        }
    }
    return UOS_ECHILD;
}

int64_t proc_thread_join(struct process *p,uint64_t tid)
{
    for (unsigned i=0;i<proc_total;++i) {
        struct process *thread=proc_task_at(i);
        if (!thread || !thread->thread_stack || thread->parent!=p->slot || proc_visible_pid(p,thread)!=tid) { continue; }
        if (!proc_live(thread)) { return proc_collect_child(thread); }
        p->wait_child=i;
        proc_set_status(p,THREAD_JOIN);
        return 0;
    }
    return UOS_ECHILD;
}

static bool service_lock(uint64_t *flags)
{
    if (proc_running || !mmu_enabled() || !mmu_dma_compatible() || !irq_timer_running()) { return false; }
    *flags=irq_save();
    if (*flags&0x80) { irq_restore(*flags);return false; }
    __asm__ volatile("mrs %0, ttbr0_el1" : "=r"(proc_kernel_root));
    return true;
}

bool process_service_start_limited(const struct app_args *args,const char *name,const char *dependency,
                                   const struct process_service_limits *limits)
{
    if (!name) { name="default"; }
    size_t bytes=proc_length(name);
    if (!app_args_valid(args) || !bytes || bytes>SERVICE_NAME_MAX || !limits || limits->permissions>UOS_POLICY_ALL ||
        limits->bind_port>65535 || (limits->bind_port && !(limits->permissions&UOS_ALLOW_NETWORK)) ||
        limits->descriptors>UOS_NUMBERED_FD_MAX || limits->cpu_period_ms>1000 ||
        (!!limits->cpu_quota_ms!=!!limits->cpu_period_ms) || limits->cpu_quota_ms>limits->cpu_period_ms ||
        (limits->cpu_quota_ms && !timer_frequency()) ||
        (limits->interval_seconds && (dependency || !limits->budget_seconds ||
         limits->budget_seconds>limits->interval_seconds || limits->interval_seconds>86400)) ||
        !service_dependency_live(dependency)) { return false; }
    for (size_t i=0;i<bytes;++i) {
        char c=name[i];
        if (!((c>='a' && c<='z') || (c>='0' && c<='9') || c=='-' || c=='_' || c=='.')) { return false; }
    }
    struct supervised_service *s=service_find(name);
    if (s && (s->enabled || s->cleanup_failed)) { return false; }
    bool existing=s!=NULL;
    unsigned vacant=0;
    if (!s) {
        for (struct supervised_service *slot=proc_services;slot && slot->slot==vacant;slot=slot->next) {
            if (!s && !slot->enabled && !slot->cleanup_failed && !slot->task) { s=slot; }
            ++vacant;
        }
    }
    bool create=!existing && vacant<SERVICE_SLOT_BASE-1 && (!proc_service_limit || vacant<proc_service_limit);
    uint64_t flags;
    if ((!s && !create) || !service_lock(&flags)) { return false; }
    if (create) {
        unsigned charge=0;
        if (!page_budget_resize(&proc_service_budget,&charge,SERVICE_RECORD_PAGES)) {
            console_write("Service configuration refused: page budget exhausted.\n");
            irq_restore(flags);return false;
        }
        s=kmalloc(sizeof(*s));
        if (!s) {
            (void)page_budget_resize(&proc_service_budget,&charge,0);
            irq_restore(flags);return false;
        }
        struct supervised_service **link=proc_service_link(vacant);
        s->next=*link;
        s->slot=vacant;
        *link=s;
        if (vacant>=proc_service_extent) { proc_service_extent=vacant+1; }
    }
    struct supervised_service *next=s->next;
    unsigned slot=s->slot;
    proc_zero(s,sizeof(*s));
    s->next=next;s->slot=slot;
    s->args=*args;
    const char *cwd=filesystem_cwd();
    proc_copy(s->cwd,cwd,proc_length(cwd)+1);
    proc_copy(s->name,name,bytes+1);
    if (dependency) { proc_copy(s->dependency,dependency,proc_length(dependency)+1); }
    s->retry_limit=limits->custom_retries ? limits->retries : SERVICE_DEFAULT_RETRIES;
    s->retries_left=s->retry_limit;
    s->permissions=limits->permissions;
    s->binding=limits->binding;
    s->uid=limits->uid;s->gid=limits->gid;s->page_limit=limits->pages;s->bind_port=limits->bind_port;
    s->cpu_quota_ms=limits->cpu_quota_ms;s->cpu_period_ms=limits->cpu_period_ms;s->descriptors=limits->descriptors;
    proc_copy(s->sandbox_root,limits->sandbox_root,sizeof(s->sandbox_root));
    proc_copy(s->sandbox_peer,limits->sandbox_peer,sizeof(s->sandbox_peer));
    s->sandbox_interface=limits->sandbox_interface;s->sandbox_port=limits->sandbox_port;
    proc_service_tick=UINT64_MAX;
    if (limits->interval_seconds) {
        uint64_t hz=timer_frequency();
        s->interval=hz*limits->interval_seconds;
        s->budget=hz*limits->budget_seconds;
        s->next_run=timer_ticks();s->enabled=true;
    } else { s->enabled=service_load(s); }
    irq_restore(flags);
    return s->enabled;
}

bool process_service_start(const struct app_args *args,const char *name,const char *dependency,unsigned permissions)
{
    const struct process_service_limits limits={.permissions=permissions};
    return process_service_start_limited(args,name,dependency,&limits);
}

const struct tcp_binding *proc_service_binding(const struct process *p)
{
    return p->listen_binding.family ? &p->listen_binding : NULL;
}

bool proc_sandbox_tcp(const struct process *p,const struct uos_tcp_peer *peer)
{
    const struct process_namespaces *ns=&p->namespaces;
    if (!ns->signed_sandbox) { return true; }
    enum net_link_id interface;
    return ns->sandbox_port && peer->port==ns->sandbox_port &&
        net_equal(peer->ipv4,ns->sandbox_peer,4) &&
        tcp_route4(peer->ipv4,&interface,NULL,NULL) && interface==ns->sandbox_interface;
}

int64_t proc_service_listen(struct process *p,uint64_t owner,unsigned port,bool v6,unsigned connections,unsigned bytes)
{
    if (p->namespaces.signed_sandbox) { return UOS_EACCES; }
    uint64_t predecessor=0;
    if (p->slot>=SERVICE_SLOT_BASE) {
        for (const struct supervised_service *s=proc_services;s;s=s->next) {
            if (s->task!=p) { continue; }
            if (s->bind_port && port!=s->bind_port) {
                audit_record(UOS_AUDIT_SERVICE,process_pid(p),p->uid,(UINT64_C(1)<<32)|port);
                return UOS_EACCES;
            }
            if (s->roll_state!=1) { break; }
            if (v6 || owner!=proc_numbered_owner(p->owner) || port!=s->roll_port) { return UOS_EACCES; }
            predecessor=s->roll_owner;
            break;
        }
    }
    return tcp_listen_bound(owner,(uint16_t)port,v6,connections,bytes,predecessor,proc_service_binding(p));
}

bool process_service_roll(const char *old,const char *candidate,unsigned port,const struct app_args *args)
{
    const struct supervised_service *s=service_find(old);
    if (!s || s->sandbox_root[0] || s->interval || !s->enabled || !proc_live(s->task) || !port || port>65535) { return false; }
    const struct process_service_limits limits={.uid=s->uid,.gid=s->gid,.pages=s->page_limit,
        .cpu_quota_ms=s->cpu_quota_ms,.cpu_period_ms=s->cpu_period_ms,.descriptors=s->descriptors,
        .retries=s->retry_limit,.custom_retries=true,.permissions=s->permissions,.binding=s->binding,.bind_port=s->bind_port};
    const uint64_t owner=proc_numbered_owner(s->task->owner);
    if (!process_service_start_limited(args,candidate,s->dependency,&limits)) { return false; }
    struct supervised_service *next=service_find(candidate);
    next->roll_owner=owner;
    next->roll_port=port;
    next->roll_deadline=proc_wait_until(2000);
    next->roll_state=1;
    return true;
}

bool process_service_restart(const char *name)
{
    struct supervised_service *s=service_find(name ? name : "default");
    uint64_t flags;
    if (!s || s->cleanup_failed || !service_dependency_live(s->dependency) || !service_lock(&flags)) { return false; }
    bool ok=service_restart(s);
    irq_restore(flags);
    return ok;
}

const char *process_desktop_service_request(unsigned vt,const char *name,bool restart)
{
    unsigned uid=process_desktop_uid(vt);
    if (uid) {
        audit_record(UOS_AUDIT_SERVICE,0,uid,(UINT64_C(2)<<32)|restart);
        return "Administrator required";
    }
    if (desktop_service.pending) { return "Service action already queued"; }
    if (!service_find(name)) { return "Service unavailable"; }
    proc_copy(desktop_service.name,name,proc_length(name)+1);
    desktop_service.restart=restart;
    desktop_service.result=NULL;
    desktop_service.pending=true;
    return NULL;
}

const char *process_desktop_service_result(void)
{
    const char *result=desktop_service.result;
    desktop_service.result=NULL;
    return result;
}

unsigned process_desktop_services(char names[][SERVICE_NAME_MAX+1],bool *enabled,unsigned capacity)
{
    unsigned n=0;
    for (const struct supervised_service *s=proc_services;s && n<capacity;s=s->next) {
        proc_copy(names[n],s->name,proc_length(s->name)+1);
        enabled[n++]=s->enabled;
    }
    return n;
}

void process_service_stop(const char *name)
{
    struct supervised_service *s=service_find(name ? name : "default");
    if (s) {
        uint64_t flags=irq_save();
        service_disable(s);
        irq_restore(flags);
    }
}

bool process_service_forget(const char *name)
{
    struct supervised_service *s=service_find(name ? name : "default");
    if (proc_running || !s || s->enabled || s->task || s->cleanup_failed) { return false; }
    uint64_t flags=irq_save();
    *proc_service_link(s->slot)=s->next;
    if (s->slot+1==proc_service_extent) {
        proc_service_extent=0;
        for (const struct supervised_service *row=proc_services;row;row=row->next) { proc_service_extent=row->slot+1; }
    }
    bool clean=kfree(s);
    unsigned charge=SERVICE_RECORD_PAGES;
    if (clean) { clean=page_budget_resize(&proc_service_budget,&charge,0); }
    irq_restore(flags);
    return clean;
}

static void service_print(const struct supervised_service *s,bool named)
{
    console_write("Service");
    if (named) {
        console_write(" name=");console_write(s->name);
        console_write(" depends=");console_write(s->dependency[0] ? s->dependency : "-");
    }
    const struct process *p=s->task;
    console_write(" enabled=");console_write(s->enabled ? "yes" : "no");
    console_write(" active=");console_write(proc_live(p) ? "yes" : "no");
    console_write(" launches=");console_u64(s->launches);
    console_write(" restarts=");console_u64(s->restarts);
    console_write(" last_reason=");console_u64(s->last.reason);
    console_write(" last_code=");console_u64(s->last.code);
    console_write(" cleanup=");console_write(s->cleanup_failed ? "failed" : "ok");
    if (proc_live(p)) {
        console_write(" pid=");console_u64(process_pid(p));
        console_write(" path=");console_write(p->path);
    }
    if (s->last.reason==UOS_STOP_FAULT) {
        console_write(" ESR=");console_hex(s->last.esr);
        console_write(" PC=");console_hex(s->last.pc);
        if (s->last.flags&UOS_FAULT_FAR_VALID) { console_write(" FAR=");console_hex(s->last.far); }
    }
    if (named || s->permissions!=UOS_POLICY_ALL) {
        console_write(" permissions=");console_u64(s->permissions);
    }
    if (s->roll_state) {
        console_write(" rollout=");
        console_write(s->roll_state==1 ? "pending" : s->roll_state==2 ? "published" : "failed");
    }
    console_write(" retry_budget=");console_u64(s->retry_limit);
    console_write(" retries_left=");console_u64(s->retries_left);
    if (s->interval) {
        console_write(" interval_seconds=");console_u64(s->interval/timer_frequency());
        console_write(" budget_seconds=");console_u64(s->budget/timer_frequency());
    }
    if (s->page_limit || s->descriptors || s->cpu_quota_ms) {
        console_write(" max_processes=1 max_pages=");console_u64(s->page_limit);
        console_write(" max_descriptors=");console_u64(s->descriptors);
        console_write(" cpu_quota_ms=");console_u64(s->cpu_quota_ms);
        console_write(" cpu_period_ms=");console_u64(s->cpu_period_ms);
        console_write(" charged_pages=");console_u64(p ? p->page_charge : 0);
        console_write(" open_descriptors=");console_u64(p ? proc_descriptor_count(p) : 0);
        if (p && p->group) {
            console_write(" cpu_used_us=");console_u64(proc_ticks_us(p->group->proc_total,timer_frequency()));
            console_write(" throttled=");console_u64(p->group->throttled);
        }
    }
    console_write("\n");
}

void process_service_info(const char *name)
{
    const struct supervised_service *s=service_find(name ? name : "default");
    if (s) { service_print(s,name!=NULL); }
    else if (name) { console_write("No such service.\n"); }
    else { console_write("Service enabled=no active=no launches=0 restarts=0 last_reason=0 last_code=0 cleanup=ok\n"); }
}

void process_service_list(void)
{
    for (const struct supervised_service *s=proc_services;s;s=s->next) { service_print(s,true); }
    if (!proc_services) { console_write("No configured services.\n"); }
}

void process_service_matrix(void)
{
    console_write("Service privilege matrix v1\n");
    for (const struct supervised_service *s=proc_services;s;s=s->next) {
        console_write(s->name);console_write(" uid=");console_u64(s->uid);
        console_write(" gid=");console_u64(s->gid);
        console_write(" permissions=");console_u64(s->permissions);
        console_write(" tcp_bind=");console_u64(s->bind_port);
        console_write(" interface=");console_u64(s->binding.family ? s->binding.interface : 0);
        console_write(" family=");console_u64(s->binding.family);
        console_write(" umask=");console_write(s->uid ? "077\n" : "000\n");
    }
}

struct service_summary process_service_summary(void)
{
    struct service_summary summary={0};
    for (const struct supervised_service *s=proc_services;s;s=s->next) {
        ++summary.configured;
        summary.active+=proc_live(s->task);
        summary.failed+=s->last.code!=0;
        summary.scheduled+=s->interval!=0;
        summary.restricted+=s->uid!=0 || s->permissions!=UOS_POLICY_ALL || s->bind_port!=0;
    }
    return summary;
}

void process_service_step(void)
{
    bool enabled=false;
    for (const struct supervised_service *s=proc_services;s;s=s->next) { enabled|=s->enabled; }
    if (!enabled) { return; }
    uint64_t now=timer_ticks();
    if (now==proc_service_tick && irq_timer_running()) { return; }
    proc_service_tick=now;
    uint64_t flags=irq_save();
    proc_service_slice=true;
    proc_refresh();
    unsigned next=proc_next_ready(proc_service_cursor,proc_total,proc_service_extent);
    if (!(flags&0x80) && next!=NO_TASK) {
        struct process *p=proc_task_at(next);
        unsigned foreground=proc_current;
        proc_current=next;proc_running=true;
        proc_service_cursor=(next-SERVICE_SLOT_BASE+1)%proc_service_extent;
        p->last_cpu=0;
        p->slice_left=p->quantum_ticks;
        ++p->dispatches;
        if (proc_deliver_signal(p,&p->context)) {
            mmu_switch_context(process_ttbr0(p));
            proc_fp_switch_to(p);
            if (p->group) { proc_group_enter(p); }
            process_arch_enter(&p->context,p->sp,p->thread_pointer);
        } else if (proc_live(p)) { proc_stop_process(p,FAULTED,125,0); }
        proc_current=foreground;proc_running=false;
    }
    proc_service_slice=false;
    irq_restore(flags);
}

static struct background_resources background_usage(void)
{
    struct background_resources usage={.pages=network_worker_dma_pages()+vfs_data_owned_pages()};
    uint32_t shared=0;
    for (const struct supervised_service *s=proc_services;s;s=s->next) {
        const struct process *p=s->task;
        usage.cleanup_failed|=s->cleanup_failed;
        if (!p) { continue; }
        usage.pages+=user_vm_mark_owned(&p->vm,true);
        usage.pages+=PROCESS_CONTEXT_PAGES+2+p->tables.count;
        for (unsigned j=0;j<p->map_count;++j) {
            unsigned slot=proc_shared_elf_slot(&p->maps[j]);
            uint32_t bit=slot<ELF_SHARED_LIMIT ? 1u<<slot : 0;
            usage.pages+=!(shared&bit);
            shared|=bit;
        }
        usage.handles+=kfile_owner_count(p->owner)+kfile_owner_count(proc_numbered_owner(p->owner))+
            local_socket_pending_files(p->owner)+
            kfile_owner_count(proc_ipc_escrow(p))+kfile_owner_count(proc_vm_file_owner(p->owner))+
            kfile_owner_count(proc_vm_file_owner(proc_numbered_owner(p->owner)));
    }
    for (const struct supervised_service *s=proc_services;s;s=s->next) {
        if (s->task) { (void)user_vm_mark_owned(&s->task->vm,false); }
    }
    return usage;
}

static void save_report(unsigned slot,const struct process *p)
{
    if (slot>=PROCESS_LIMIT && !proc_full_reports) { return; }
    struct process_report *report=proc_full_reports ? &proc_full_reports[slot] : &proc_reports[slot];
    *report=(struct process_report){.status=p->status,.code=p->code,.calls=p->calls,
        .dispatches=p->dispatches,.sleeps=p->sleeps,.wakes=p->wakes,.lines=p->lines,.execs=p->execs,
        .heap_live=p->heap.live,.heap_peak=p->heap.peak,.heap_allocations=p->heap.allocations,
        .heap_frees=p->heap.free_calls,.has_exception=p->has_exception,.fault=proc_stop_info(p)};
    proc_copy(report->path,p->path,proc_length(p->path)+1);
    if (proc_full_reports && slot<PROCESS_LIMIT) { proc_reports[slot]=*report; }
}

void process_info(void)
{
    console_write("EL0 processes: limit=");console_u64(proc_foreground_limit);
    console_write("; private writable pages; timer preempts users only; runs=");console_u64(proc_epoch);
    console_write(" switches=");console_u64(proc_switches);console_write(" preemptions=");console_u64(proc_preemptions);console_write(" yields=");console_u64(proc_yields);
    console_write(" idle_waits=");console_u64(proc_idles);
    console_write(" terminal=");console_write(proc_interactive ? "yes" : "no");console_write(" budget_seconds=");
    if (proc_interactive && !proc_budget_seconds) { console_write("unlimited"); }else { console_u64(proc_budget_seconds); }
    console_write(" children_started=");console_u64(proc_children_spawned);console_write(" children_reaped=");console_u64(proc_children_reaped);
    console_write(" last_child_code=");console_u64((unsigned)proc_child_last_code);
    console_write(" cleanup=");console_write(proc_last_clean ? "restored" : "not-run/failed");console_write("\n");
    console_write("Pipelines: started=");console_u64(proc_pipe_runs);console_write(" completed=");console_u64(proc_pipe_completions);
    console_write(" written=");console_u64(proc_pipe_written);console_write(" read=");console_u64(proc_pipe_read);
    console_write(" reader_waits=");console_u64(proc_pipe_read_waits);console_write(" writer_waits=");console_u64(proc_pipe_write_waits);
    console_write(" left_exit=");console_u64((unsigned)proc_pipe_left_code);console_write(" right_exit=");console_u64((unsigned)proc_pipe_right_code);console_write("\n");
    console_write("FP/SIMD: boot_cpu_first_use=");console_u64(proc_fp_traps);console_write(" saves=");console_u64(proc_fp_saves);
    console_write(" loads=");console_u64(proc_fp_loads);console_write(" (worker slices save per slice)\n");
    unsigned rows=proc_full_reports || proc_total<PROCESS_LIMIT ? proc_total : PROCESS_LIMIT;
    for (unsigned i=0;i<rows;++i) {
        const struct process_report *p=proc_full_reports ? &proc_full_reports[i] : &proc_reports[i];if (p->status==UNUSED) { continue; }console_write("process=");console_u64(i);console_write(" path=");console_write(p->path);
        console_write(" state=");console_write(p->status==EXITED ? "exited" : p->status==FAULTED ? "faulted" : p->status==TIMED_OUT ? "timeout" : p->status==CANCELLED ? "cancelled" : p->status==OOM_KILLED ? "oom" : "not-run");
        console_write(" code=");console_u64((unsigned)p->code);console_write(" syscalls=");console_u64(p->calls);console_write(" dispatches=");console_u64(p->dispatches);
        console_write(" sleeps=");console_u64(p->sleeps);console_write(" wakes=");console_u64(p->wakes);
        console_write(" input_lines=");console_u64(p->lines);
        console_write(" execs=");console_u64(p->execs);
        console_write(" heap_live_pages=");console_u64(p->heap_live);console_write(" heap_peak_pages=");console_u64(p->heap_peak);
        console_write(" heap_allocations=");console_u64(p->heap_allocations);console_write(" heap_free_calls=");console_u64(p->heap_frees);
        if (p->has_exception) {
            struct uos_fault_info fault=p->fault;
            console_write(" ESR=");console_hex(fault.esr);console_write(" PC=");console_hex(fault.pc);
            if (fault.flags&UOS_FAULT_FAR_VALID) { console_write(" FAR=");console_hex(fault.far); }
        }
        console_write("\n");
    }
}

int proc_run(const char *const *paths,unsigned count,unsigned repeat,const struct app_args *args,bool terminal,unsigned seconds,bool multicore)
{
    uint64_t requested=(uint64_t)count+repeat-1;
    if (!paths || !count || !repeat || requested>=SERVICE_SLOT_BASE || (proc_foreground_limit && requested>proc_foreground_limit) ||
        (terminal && requested!=1 && requested!=VT_COUNT) || proc_running || !mmu_enabled() || !mmu_dma_compatible() || !irq_timer_running() || proc_epoch>=(1ULL<<60)-2) {
        console_write("App run refused: require mmuinit, irqinit, timerstart and 1..");
        console_u64(proc_foreground_limit);console_write(" valid paths.\n");return 2;
    }
    unsigned worker_mask,workers=smp_user_workers(&worker_mask);
    if (multicore && workers<2) {
        console_write("Multicore EL0 requires two routed workers. Use smpstart and smpirq on.\n");return 2;
    }
    uint64_t flags=irq_save();if (flags&0x80) { irq_restore(flags);console_write("App run refused: CPU IRQs must be unmasked.\n");return 2; }
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
    (void)platform_rng_prepare(proc_entropy_dtb);
#endif
    struct page_stats before=pages_stats();struct heap_stats heap=heap_get_stats();unsigned handles=kfile_count();
    struct background_resources original_background=background_usage();
    __asm__ volatile("mrs %0, ttbr0_el1" : "=r"(proc_kernel_root));
    proc_zero(proc_reports,sizeof(proc_reports));++proc_epoch;proc_total=0;proc_current=0;proc_switches=proc_preemptions=proc_yields=proc_idles=0;proc_last_clean=false;bool loaded=true,clean=true;
    proc_children_spawned=proc_children_reaped=0;proc_child_last_code=0;proc_child_cleanup_failed=false;
    proc_zero(&proc_channel,sizeof(proc_channel));proc_pipe_runs=proc_pipe_completions=proc_pipe_written=proc_pipe_read=proc_pipe_read_waits=proc_pipe_write_waits=0;proc_pipe_left_code=proc_pipe_right_code=0;
    proc_interactive=terminal;proc_budget_seconds=seconds;proc_cpu_online=1|(worker_mask<<1);
    proc_virtual_focus=0;proc_virtual_count=terminal ? (unsigned)requested : 0;proc_vt_prefix=false;
    proc_zero(proc_vt_inputs,sizeof(proc_vt_inputs));
    for (unsigned i=0;i<requested;++i) {
        const char *path=paths[i<repeat ? 0 : i-repeat+1];
        if (!path) { loaded=false;break; }
        struct process *p=proc_allocate_task(i);
        if (!p) { console_write("App load failed: process allocation exhausted.\n");loaded=false;break; }
        proc_total=i+1;
        if (load(p,path,filesystem_cwd(),args,NULL)) { loaded=false;break; }
        p->vt=terminal ? i : 0;
        if (proc_desktop_session) {
            if (desktop_credentials) {
                p->uid=desktop_credentials->uid;p->gid=desktop_credentials->gid;
                p->permissions&=desktop_credentials->capabilities;p->file_mask=077;
                if (!user_vm_restrict(&p->vm,p->asid)) { loaded=false;break; }
                char home[RAMFS_PATH_MAX];
                if (accounts_home(p->uid,p->gid,home)) {
                    proc_copy(p->cwd,home,proc_length(home)+1);
                    (void)app_env_set(&p->environment,"HOME",home);
                }
            }
            uint64_t pair[2];
            if (local_socket_pty(p->owner,pair)) { loaded=false;break; }
            proc_desktop_masters[i]=pair[0];
            (void)local_socket_pty_mode(pair[0],0,true);
            for (unsigned fd=0;fd<3;++fd) {
                if (fd && !local_socket_retain(pair[1])) { loaded=false;break; }
                p->numbered[fd]=(struct numbered_fd){.token=pair[1],.kind=FD_LOCAL,.flags=NUMBERED_PTY};
            }
            unsigned columns=80,rows=24;
            (void)framebuffer_console_size(&columns,&rows);
            process_desktop_size(i,columns,rows);
            if (!loaded) { break; }
        }
    }
    proc_zero(process_io.elf,sizeof(process_io.elf));
    if (loaded) {
        for (struct process *p=proc_tasks;p;p=p->next) { record_event(p,UOS_PROCESS_EVENT_START,0); }
        if (proc_interactive && !proc_budget_seconds) {
            console_write("Terminal assigned to EL0; shell stays open until exit.\n");
        } else if (proc_interactive) {
            console_write("Terminal assigned to EL0; Ctrl+C cancels; session_seconds=");console_u64(proc_budget_seconds);console_write("\n");
        }
        proc_started=timer_ticks();proc_running=true;proc_network_checkpoint=false;
        mmu_publish_user_code();
        bool first=true;
        if (workers) { proc_fp_release();proc_run_remote(worker_mask,workers,flags); }
        else for (;;) {
            balloon_service();
            platform_health_service(false);
            network_worker_service();
            proc_refresh();
            if (!proc_foreground_live()) { break; }
            proc_service_file_hashes(flags);
            bool checkpoint=proc_network_checkpoint;
            proc_network_checkpoint=false;
            unsigned slots=proc_scheduled_slots();
            const struct process *old=proc_task_at(proc_current);
            bool resume=checkpoint && proc_live(old) && old->status==READY && old->slice_left &&
                (!old->group || proc_group_remaining(old->group,timer_ticks()));
            unsigned next=resume ? proc_current : proc_next_ready(first ? 0 : proc_scheduled_ordinal(proc_current)+1,0,slots);
            if (next==NO_TASK) {
                proc_idle_wait(flags);continue;
            }
            if (!resume) { proc_dispatch(next,checkpoint); }
            first=false;
            struct process *p=proc_task_at(next);
            if (!proc_deliver_signal(p,&p->context)) {
                if (proc_live(p)) { proc_stop_process(p,FAULTED,125,0); }
                continue;
            }
            mmu_switch_context(process_ttbr0(p));proc_fp_switch_to(p);proc_group_enter(p);
            if (p->debug_child) { proc_debug_prepare(p,&p->context); }
            process_arch_enter(&p->context,p->sp,p->thread_pointer);
        }
        proc_fp_release();
        proc_running=false;
    }
    proc_zero(proc_vt_inputs,sizeof(proc_vt_inputs));
    bool success=loaded;
    if (proc_total>PROCESS_LIMIT) { proc_full_reports=kcalloc(proc_total,sizeof(*proc_full_reports)); }
    while (proc_tasks) {
        struct process *p=proc_tasks;
        unsigned i=p->slot;
        if (p->status!=UNUSED && (p->status!=EXITED || p->code)) { success=false; }
        if (!(loaded && p->status!=UNUSED ? proc_reap_process(p) : proc_release(p))) { clean=false; }
        if (p->status!=UNUSED) { save_report(i,p); }
        if (!proc_free_task(i)) { clean=false; }
    }
    for (unsigned i=0;i<VT_COUNT;++i) {
        if (proc_desktop_masters[i]) { local_socket_close(proc_desktop_masters[i]);proc_desktop_masters[i]=0; }
    }
    if (proc_desktop_session) { desktop_clip_clear(); }
    struct page_stats after=pages_stats();struct heap_stats final=heap_get_stats();
    /* Charge heap, service, network and storage pages to their own lifetimes. All
     * foreground process pages and private descriptors must be released. */
    struct background_resources final_background=background_usage();
    unsigned before_heap=heap.pages+heap.metadata_pages+heap.virtual_table_pages;
    unsigned after_heap=final.pages+final.metadata_pages+final.virtual_table_pages;
    proc_last_clean=clean && !proc_foreground_waits.count && !proc_foreground_budget.used && !proc_child_cleanup_failed && !final_background.cleanup_failed &&
        before.allocated_pages+after_heap+final_background.pages==after.allocated_pages+before_heap+original_background.pages &&
        before.free_pages+before_heap+original_background.pages==after.free_pages+after_heap+final_background.pages &&
        handles+final_background.handles==kfile_count()+original_background.handles && heap_check() && mmu_dma_compatible();
    irq_restore(flags);process_info();
    if (!kfree(proc_full_reports)) { proc_last_clean=false; }
    proc_full_reports=NULL;
    console_write(proc_last_clean ? "App resources restored; monitor ready.\n" : "FAIL: application resource restoration.\n");
    if (vfs_data_failed()) { vfs_data_info();platform_storage_info(); }
    return !loaded ? 2 : success && proc_last_clean ? 0 : 1;
}

int process_run(const char *const *paths,unsigned count) { return proc_run(paths,count,1,NULL,false,PROCESS_BATCH_SECONDS,false); }

int process_run_multi(const char *const *paths,unsigned count,unsigned seconds)
{ return process_run_repeated(paths,count,1,seconds,true); }

int process_run_repeated(const char *const *paths,unsigned count,unsigned repeat,unsigned seconds,bool multicore)
{
    if (multicore && (!seconds || seconds>PROCESS_MULTI_MAX_SECONDS ||
        ((uint64_t)count+repeat<=2))) { return 2; }
    return proc_run(paths,count,repeat,NULL,false,seconds,multicore);
}

static int exec_args(const struct app_args *args,bool terminal,unsigned seconds)
{
    if (!app_args_valid(args)) { return 2; }const char *paths[]={args->bytes};return proc_run(paths,1,1,args,terminal,seconds,false);
}

int process_exec(const struct app_args *args) { return exec_args(args,false,2); }

int process_exec_timed(const struct app_args *args,unsigned seconds)
{ return exec_args(args,false,seconds); }

int process_terminal(const struct app_args *args,unsigned seconds) { return seconds && seconds<=300 ? exec_args(args,true,seconds) : 2; }

int proc_shell(bool multicore)
{
    struct app_args args;
    if (!app_args_parse("/boot/SHELL.ELF",&args)) { return 2; }
    const char *paths[]={args.bytes};
    return proc_run(paths,1,1,&args,true,0,multicore);
}

int process_shell(void) { return proc_shell(false); }

int process_shell_multi(void) { return proc_shell(true); }

int process_shell_vts(void)
{
    const char *paths[VT_COUNT]={"/boot/SHELL.ELF","/boot/SHELL.ELF","/boot/SHELL.ELF","/boot/SHELL.ELF"};
    if (!framebuffer_console_vts_start()) { return 2; }
    console_write("Virtual consoles: Alt+F1..F4 on USB keyboard, Ctrl+^ then 1..4 over serial.\n");
    int result=proc_run(paths,VT_COUNT,1,NULL,true,0,false);
    framebuffer_console_vts_stop();return result;
}

int process_shell_desktop(void)
{ return process_shell_desktop_as(NULL); }

int process_shell_desktop_as(const struct uos_credentials *credentials)
{
    const char *paths[VT_COUNT]={"/boot/SHELL.ELF","/boot/SHELL.ELF","/boot/SHELL.ELF","/boot/SHELL.ELF"};
    struct app_args args;
    if (!app_args_parse("/boot/SHELL.ELF --stream",&args)) { return 2; }
    desktop_clip_clear();
    desktop_credentials=credentials;
    proc_desktop_session=true;
    int result=proc_run(paths,VT_COUNT,1,&args,true,0,false);
    proc_desktop_session=false;desktop_credentials=NULL;return result;
}

bool process_test(void)
{
    struct page_stats pages=pages_stats();struct heap_stats heap=heap_get_stats();unsigned handles=kfile_count();
    char path[RAMFS_PATH_MAX];bool dir;
    if (vfs_resolve("/","/tmp/user-note.txt",path,&dir)!=FS_NOT_FOUND) { console_write("App test refused: /tmp/user-note.txt already exists.\n");return false; }
    const char *normal[]={"/boot/HELLO.ELF","/boot/COUNTER.ELF","/boot/FILES.ELF"};
    int r=process_run(normal,3);bool good=r==0;
    /* FILES deliberately creates a RAM file; remove it before judging the
     * global baseline. process_run reports the app's live file separately. */
    if (vfs_remove("/tmp/user-note.txt",false)!=FS_OK) { good=false; }
    const char *guarded[]={"/boot/BADPTR.ELF","/boot/LEAK.ELF","/boot/FAULT.ELF"};
    r=process_run(guarded,3);good=r==1 && proc_last_clean && proc_reports[0].status==EXITED && !proc_reports[0].code && proc_reports[1].status==EXITED && !proc_reports[1].code && proc_reports[2].status==FAULTED && good;
    const char *permissions[]={"/boot/KERN.ELF","/boot/TEXT.ELF","/boot/XSTACK.ELF"};
    r=process_run(permissions,3);good=r==1 && proc_last_clean && good;
    for (unsigned i=0;i<3;++i) {
        unsigned ec=(unsigned)(proc_reports[i].fault.esr>>26),fsc=(unsigned)proc_reports[i].fault.esr&63;
        if (proc_reports[i].status!=FAULTED || ec!=(i==2 ? 0x20u : 0x24u) || fsc<13 || fsc>15) { good=false; }
    }
    const char *preempt[]={"/boot/BUSY.ELF","/boot/SPIN.ELF"};
    r=process_run(preempt,2);good=r==1 && proc_last_clean && proc_preemptions>0 && proc_reports[0].status==EXITED && !proc_reports[0].code && proc_reports[1].status==TIMED_OUT && good;
    struct page_stats after=pages_stats();struct heap_stats final=heap_get_stats();
    return good && heap_check() && heap.objects==final.objects && heap.pages==final.pages && heap.capacity_bytes==final.capacity_bytes &&
        pages.allocated_pages==after.allocated_pages && pages.free_pages==after.free_pages && handles==kfile_count();
}

bool process_tools_test(void)
{
    struct page_stats before=pages_stats();struct heap_stats heap=heap_get_stats();unsigned handles=kfile_count();
    char cwd[RAMFS_PATH_MAX];proc_copy(cwd,filesystem_cwd(),proc_length(filesystem_cwd())+1);
    struct app_args args;bool good=app_args_parse("/boot/TOOLCHK.ELF \"hello world\" \"Jack's\" \"\"",&args);
    if (!good) { return false; }good=process_exec(&args)==0;
    const char *sleepers[]={"/boot/SLEEPER.ELF","/boot/SLEEPER.ELF","/boot/SLEEPER.ELF"};
    good=process_run(sleepers,3)==0 && proc_idles>0 && good;
    for (unsigned i=0;i<3;++i) { if (proc_reports[i].sleeps!=3 || proc_reports[i].wakes!=3) { good=false; } }
    const char *mixed[]={"/boot/SLEEPER.ELF","/boot/BUSY.ELF"};
    good=process_run(mixed,2)==0 && proc_reports[0].sleeps==3 && proc_reports[0].wakes==3 && good;
    const char *timeout[]={"/boot/DOZER.ELF"};
    good=process_run(timeout,1)==1 && proc_last_clean && proc_reports[0].status==TIMED_OUT && proc_idles>0 && good;
    struct page_stats after=pages_stats();struct heap_stats final=heap_get_stats();
    for (unsigned i=0;cwd[i] || filesystem_cwd()[i];++i) { if (cwd[i]!=filesystem_cwd()[i]) { good=false;break; } }
    return good && heap_check() && handles==kfile_count() && heap.pages==final.pages && heap.objects==final.objects && heap.capacity_bytes==final.capacity_bytes &&
        before.allocated_pages==after.allocated_pages && before.free_pages==after.free_pages;
}
