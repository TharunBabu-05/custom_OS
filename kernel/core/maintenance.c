#include "maintenance.h"
#include "console.h"
#include "cpu.h"
#include "flight.h"
#include "memory.h"
#include "namespace.h"
#include "process.h"
#include "resources.h"
#include "ourfs_v7.h"
#include "vfs.h"

static const char log_path[]="/data/maintenance.log",previous_path[]="/data/maintenance.prev";
static struct schedule {
    uint64_t period,next,runs,failures;
} scrub_schedule,rotate_schedule;
static struct ourfs_v7_scrub scrub;
static uint64_t scrub_budget,scrub_deadline,scrub_revision,poll_at;
static bool scrubbing;
static _Alignas(16) unsigned char scrub_buffer[OURFS_V7_BLOCK_SECTORS*OURFS_V7_SECTOR];

static bool equal(const char *a,const char *b)
{ while (*a && *a==*b) { ++a;++b; }return *a==*b; }

static void log_scrub(const char *result)
{
    ++scrub_schedule.runs;
    if (!equal(result,"ok")) { ++scrub_schedule.failures; }
    scrubbing=false;
    char text[512];
    size_t used=0;
    enum fs_result r=vfs_read(log_path,0,text,sizeof(text),&used);
    if (r!=FS_OK && r!=FS_NOT_FOUND) { return; }
    struct proc_output out={.data=text,.used=used,.total=used,.capacity=sizeof(text)};
    proc_text(&out,"scrub ");proc_text(&out,result);proc_text(&out,"\n");
    if (out.total<=sizeof(text)) { (void)vfs_write(log_path,text,out.used); }
}

void maintenance_poll(uint64_t now)
{
    if ((!scrub_schedule.period && !rotate_schedule.period) || now<poll_at) { return; }
    uint64_t hz=timer_frequency();
    poll_at=now+hz/100+1;
    if (!vfs_data_mounted()) { return; }
    unsigned uid,gid;
    fs_get_identity(&uid,&gid);vfs_identity(0,0);
    if (!scrubbing && scrub_schedule.period && now>=scrub_schedule.next) {
        scrub=(struct ourfs_v7_scrub){0};scrubbing=true;
        scrub_deadline=now+scrub_budget;scrub_revision=vfs_v7_revision();
        scrub_schedule.next=now+scrub_schedule.period;
    }
    if (scrubbing) {
        if (now>=scrub_deadline) { log_scrub("timeout"); }
        else if (scrub_revision!=vfs_v7_revision()) { log_scrub("changed"); }
        else if (vfs_data_v7_scrub_step(&scrub,scrub_buffer)!=FS_OK) { log_scrub("error"); }
        else if (scrub.done) { log_scrub("ok"); }
    } else if (rotate_schedule.period && now>=rotate_schedule.next) {
        rotate_schedule.next=now+rotate_schedule.period;
        enum fs_result r=vfs_publish("/",log_path,previous_path);
        ++rotate_schedule.runs;
        if (r!=FS_OK && r!=FS_NOT_FOUND) { ++rotate_schedule.failures; }
    }
    vfs_identity(uid,gid);
}

static void json_number(struct proc_output *out,const char *key,uint64_t value)
{ proc_text(out,key);proc_number(out,value,10,0); }

static void support_export(const char *path)
{
    struct service_summary service=process_service_summary();
    struct page_stats pages=pages_stats();
    struct block_cache_stats block=block_cache_stats();
    struct flight_marker markers[32];
    unsigned count=flight_recent(markers,32),events[FLIGHT_KERNEL_SWITCH+1]={0};
    for (unsigned i=0;i<count;++i) { if (markers[i].kind<=FLIGHT_KERNEL_SWITCH) { ++events[markers[i].kind]; } }
    unsigned claims=0;
    struct resource_claim claim;
    for (unsigned i=0;i<RESOURCE_SLOTS;++i) { claims+=resource_get(i,&claim); }
    char text[768];
    struct proc_output out={.data=text,.capacity=sizeof(text)};
    proc_text(&out,"{\"format\":\"ouros-support\",\"version\":1,\"devices\":{");
    json_number(&out,"\"claims\":",claims);
    json_number(&out,",\"block_cache_pages\":",block.pages);
    json_number(&out,",\"block_read_misses\":",block.misses);
    json_number(&out,",\"managed_pages\":",pages.managed_pages);
    proc_text(&out,"},\"services\":{");
    json_number(&out,"\"configured\":",service.configured);
    json_number(&out,",\"active\":",service.active);
    json_number(&out,",\"failed\":",service.failed);
    json_number(&out,",\"scheduled\":",service.scheduled);
    json_number(&out,",\"restricted\":",service.restricted);
    proc_text(&out,"},\"trace\":{");
    json_number(&out,"\"syscalls\":",events[FLIGHT_SYSCALL]);
    json_number(&out,",\"interrupts\":",events[FLIGHT_IRQ]);
    json_number(&out,",\"switches\":",events[FLIGHT_SWITCH]);
    json_number(&out,",\"faults\":",events[FLIGHT_FAULT]);
    json_number(&out,",\"receives\":",events[FLIGHT_RX]);
    json_number(&out,",\"kernel_switches\":",events[FLIGHT_KERNEL_SWITCH]);
    proc_text(&out,"}}\n");
    bool ok=out.total<=sizeof(text) && vfs_write(path,text,out.used)==FS_OK;
    if (ok && path[1]=='d') { ok=vfs_data_sync()==FS_OK; }
    if (ok) { console_write("Support bundle saved to ");console_write(path);console_write("\n"); }
    else { console_write("Support export failed. Check the destination mount and available space.\n"); }
}

bool maintenance_command(const char *line)
{
    if (equal(line,"support export") || equal(line,"support export exchange")) {
        support_export(equal(line,"support export") ? "/data/support.json" : "/exchange/SUPPORT.JSN");
        return true;
    }
    const char *prefix="maint";
    while (*prefix && *line==*prefix) { ++prefix;++line; }
    if (*prefix || (*line && *line!=' ')) { return false; }
    struct app_args args;
    if (app_args_parse(line,&args)) {
        if (args.count==1 && equal(args.bytes,"status")) {
            console_write("Maintenance scrub runs=");console_u64(scrub_schedule.runs);
            console_write(" failures=");console_u64(scrub_schedule.failures);
            console_write(" active=");console_write(scrubbing ? "yes" : "no");
            console_write(" rotate runs=");console_u64(rotate_schedule.runs);
            console_write(" failures=");console_u64(rotate_schedule.failures);console_write("\n");
            return true;
        }
        if (args.count==1 && equal(args.bytes,"off")) {
            scrub_schedule.period=rotate_schedule.period=0;scrubbing=false;
            console_write("Built-in maintenance schedules cleared.\n");return true;
        }
        bool is_scrub=args.count==3 && equal(args.bytes,"scrub");
        bool is_rotate=args.count==2 && equal(args.bytes,"rotate");
        unsigned interval,budget=0;
        if ((is_scrub || is_rotate) && app_args_uint(args.bytes+args.offset[1],86400,&interval) && interval &&
            (!is_scrub || (app_args_uint(args.bytes+args.offset[2],300,&budget) && budget && budget<=interval))) {
            uint64_t hz=timer_frequency();
            if (!hz || !vfs_data_v7()) { console_write("Maintenance requires a timer and mounted OurFS v7.\n");return true; }
            struct schedule *job=is_scrub ? &scrub_schedule : &rotate_schedule;
            job->period=interval*hz;job->next=timer_ticks();
            if (is_scrub) { scrub_budget=budget*hz;scrubbing=false; }
            console_write("Built-in maintenance scheduled.\n");return true;
        }
    }
    console_write("Usage: maint scrub INTERVAL BUDGET | maint rotate INTERVAL | maint status | maint off\n");
    return true;
}
