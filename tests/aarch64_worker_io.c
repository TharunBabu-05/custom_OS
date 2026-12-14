#include "user.h"

#define CHECK(condition) do { if (!(condition)) { uos_puts("FAIL: " #condition "\n");return 1; } } while (0)

struct mutation { const char *directory,*create,*unlink; };

static int mutate(const struct mutation *job)
{
    if (uos_mkdir(job->directory) || uos_replace(job->create,"lane",4)!=4 ||
        (job->unlink && uos_remove(job->unlink,0))) { return 2; }
    return uos_mkdir("/tmp/worker-race")==0 ? 0 : 1;
}

struct waiter { unsigned fd;bool poll;bool started; };

static int wait_for_close(void *context)
{
    struct waiter *job=context;
    __atomic_store_n(&job->started,true,__ATOMIC_RELEASE);
    int64_t result;
    unsigned events;
    if (job->poll) {
        struct uos_poll_fd row={.fd=(int)job->fd,.events=UOS_EVENT_READ};
        result=uos_poll(&row,1,1500);
        events=row.revents;
    } else {
        struct uos_event row={.source=UOS_EVENT_FD,.object=job->fd,.events=UOS_EVENT_READ};
        result=uos_event_wait(&row,1,1500);
        events=row.revents;
    }
    return result==1 && (events&(UOS_EVENT_HANGUP|UOS_EVENT_ERROR)) && !(events&UOS_EVENT_READ) ? 0 : 1;
}

static int cold_file_reads(void *unused)
{
    (void)unused;
    for (unsigned i=0;i<8;++i) {
        int64_t file=uos_nfd_open("/boot/WORKIO.ELF",UOS_READ);
        char bytes[256];
        if (file<0 || uos_nfd_read((unsigned)file,bytes,sizeof(bytes))!=(int64_t)sizeof(bytes) ||
            bytes[0]!=127 || uos_nfd_close((unsigned)file)) { return 1; }
    }
    return 0;
}

static int stream_writer(void *context)
{
    unsigned fd=*(const unsigned *)context;
    CHECK(!uos_sched_control(UOS_SCHED_AFFINITY,0,4) && !uos_sleep_ms(25));
    CHECK(uos_nfd_write(fd,"w",1)==1 && !uos_sleep_ms(25));
    CHECK(!uos_nfd_close(fd));
    return 0;
}

static int stream_replace(void *context)
{
    unsigned fd=*(const unsigned *)context;
    CHECK(!uos_sched_control(UOS_SCHED_AFFINITY,0,4) && !uos_sleep_ms(25));
    CHECK(uos_nfd_dup2(fd,0,0)==0);
    return 0;
}

static int worker_stream_wait(void)
{
    CHECK(!uos_sched_control(UOS_SCHED_AFFINITY,0,2));
    int pair[2];
    CHECK(!uos_pipe(pair,0));
    CHECK(uos_nfd_dup2((unsigned)pair[0],0,0)==0);
    CHECK(!uos_nfd_close((unsigned)pair[0]));
    unsigned writer=(unsigned)pair[1];
    int64_t thread=uos_thread_create(stream_writer,&writer,0);
    CHECK(thread>0);
    char byte=0;
    CHECK(uos_stdin(&byte,1)==1 && byte=='w');
    CHECK(uos_stdin(&byte,1)==0);
    CHECK(!uos_thread_join((uint64_t)thread));

    int new_pair[2];
    CHECK(!uos_pipe(pair,0) && !uos_pipe(new_pair,0));
    CHECK(uos_nfd_dup2((unsigned)pair[0],0,0)==0);
    CHECK(uos_nfd_write((unsigned)new_pair[1],"n",1)==1);
    unsigned reader=(unsigned)new_pair[0];
    thread=uos_thread_create(stream_replace,&reader,0);
    CHECK(thread>0 && uos_stdin(&byte,1)==UOS_EBADF);
    CHECK(!uos_thread_join((uint64_t)thread));
    CHECK(uos_stdin(&byte,1)==1 && byte=='n');
    CHECK(!uos_nfd_close(0) && !uos_nfd_close((unsigned)pair[0]) && !uos_nfd_close((unsigned)pair[1]));
    CHECK(!uos_nfd_close((unsigned)new_pair[0]) && !uos_nfd_close((unsigned)new_pair[1]));
    uos_puts("PASS: worker stream waited for cross-lane data, peer close and descriptor replacement.\n");
    return 0;
}

int app_main(void)
{
    const char path[]="/tmp/worker-old";
    if (uos_argc()==2) {
        char side[2];
        if (uos_arg(1,side,sizeof(side))!=1) { return 2; }
        if (side[0]=='s') { return worker_stream_wait(); }
        unsigned cpu=side[0]=='a' ? 1 : 2;
        struct uos_cpu_schedule schedule;
        if (uos_sched_control(UOS_SCHED_AFFINITY,0,1u<<cpu)) { return 3; }
        uos_yield();
        if (uos_sched_control(UOS_SCHED_CPU_GET,0,(uintptr_t)&schedule) || schedule.cpu!=cpu) { return 4; }
        const struct mutation job=side[0]=='a' ? (struct mutation){"/tmp/worker-a","/tmp/worker-a/file",path} :
            (struct mutation){"/tmp/worker-b","/tmp/worker-b/file",NULL};
        return mutate(&job);
    }
    CHECK(uos_replace(path,"old",3)==3);
    int64_t file=uos_open(path,UOS_READ);
    CHECK(file>0);
    struct app_args args;
    CHECK(app_args_parse("/boot/WORKIO.ELF a",&args));
    int64_t a=uos_spawn(&args,5);
    CHECK(app_args_parse("/boot/WORKIO.ELF b",&args));
    int64_t b=uos_spawn(&args,5);
    CHECK(a>0 && b>0);
    int64_t left=uos_wait((uint64_t)a),right=uos_wait((uint64_t)b);
    CHECK((left==0 && right==1) || (left==1 && right==0));
    CHECK(uos_replace(path,"new",3)==3);
    char bytes[3];
    CHECK(uos_read((uint64_t)file,bytes,3)==3 && bytes[0]=='o' && bytes[1]=='l' && bytes[2]=='d');
    CHECK(uos_close((uint64_t)file)==0 && uos_remove(path,0)==0);
    CHECK(!uos_remove("/tmp/worker-a/file",0) && !uos_remove("/tmp/worker-b/file",0) &&
          !uos_remove("/tmp/worker-a",1) && !uos_remove("/tmp/worker-b",1) && !uos_remove("/tmp/worker-race",1));
    uos_puts("PASS: RAMFS worker namespace and pinned reader unlink.\n");

    int old[2],replacement[2];
    CHECK(!uos_pipe(old,0) && !uos_pipe(replacement,0));
    char chunk[128]={0};
    size_t queued=0;
    for (unsigned i=0;i<128;++i) {
        int64_t count=uos_nfd_write((unsigned)old[1],chunk,sizeof(chunk));
        if (count==UOS_EAGAIN) { break; }
        CHECK(count>0 && count<=(int64_t)sizeof(chunk));
        queued+=(size_t)count;
    }
    CHECK(queued && queued<128*sizeof(chunk));
    struct uos_poll_fd full={.fd=old[1],.events=UOS_EVENT_WRITE};
    CHECK(uos_poll(&full,1,20)==0);
    while (queued) {
        int64_t count=uos_nfd_read((unsigned)old[0],chunk,sizeof(chunk));
        CHECK(count>0 && (uint64_t)count<=queued);
        queued-=(size_t)count;
    }
    CHECK(uos_poll(&full,1,20)==1 && (full.revents&UOS_EVENT_WRITE));
    struct waiter waits[]={{.fd=(unsigned)old[0],.poll=true},{.fd=(unsigned)old[0]}};
    a=uos_thread_create(wait_for_close,&waits[0],0);b=uos_thread_create(wait_for_close,&waits[1],0);
    CHECK(a>0 && b>0);
    for (unsigned i=0;i<100 && (!__atomic_load_n(&waits[0].started,__ATOMIC_ACQUIRE) ||
                              !__atomic_load_n(&waits[1].started,__ATOMIC_ACQUIRE));++i) { CHECK(!uos_sleep_ms(2)); }
    CHECK(waits[0].started && waits[1].started && !uos_sleep_ms(40));
    CHECK(uos_nfd_write((unsigned)replacement[1],"n",1)==1);
    CHECK(uos_nfd_dup2((unsigned)replacement[0],(unsigned)old[0],0)==old[0]);
    CHECK(!uos_thread_join((uint64_t)a) && !uos_thread_join((uint64_t)b));
    CHECK(uos_nfd_read((unsigned)old[0],bytes,1)==1 && bytes[0]=='n');
    struct uos_poll_fd row={.fd=old[0],.events=UOS_EVENT_READ};
    CHECK(uos_poll(&row,1,20)==0 && row.revents==0);
    CHECK(!uos_nfd_close((unsigned)replacement[1]));
    CHECK(uos_poll(&row,1,100)==1 && (row.revents&UOS_EVENT_HANGUP));
    CHECK(!uos_nfd_close((unsigned)old[0]) && !uos_nfd_close((unsigned)old[1]) &&
          !uos_nfd_close((unsigned)replacement[0]));
    uos_puts("PASS: pipe backpressure, close, timeout, and generation-safe poll and event waits.\n");

    int64_t listener=uos_nfd_tcp_listen(7007);
    CHECK(listener>=0);
    uos_puts("Worker I/O fixture listening.\n");
    a=uos_thread_create(cold_file_reads,NULL,0);
    CHECK(a>0);
    for (unsigned i=0;i<12;++i) {
        int64_t began=uos_time_us();
        CHECK(began>=0 && !uos_sleep_us(4000));
        int64_t elapsed=uos_time_us()-began;
        CHECK(elapsed>=4000 && elapsed<=200000);
    }
    CHECK(!uos_thread_join((uint64_t)a));
    struct uos_event incoming={.object=(uint64_t)listener,.source=UOS_EVENT_FD,.events=UOS_EVENT_READ};
    CHECK(uos_event_wait(&incoming,1,5000)==1 && (incoming.revents&UOS_EVENT_READ));
    int64_t peer=uos_nfd_tcp_accept((unsigned)listener);
    CHECK(peer>=0);
    incoming.object=(uint64_t)peer;
    CHECK(uos_event_wait(&incoming,1,5000)==1 && (incoming.revents&UOS_EVENT_READ));
    CHECK(uos_nfd_read((unsigned)peer,bytes,1)==1 && bytes[0]=='p');
    CHECK(!uos_nfd_close((unsigned)peer) && !uos_nfd_close((unsigned)listener));
    uos_puts("PASS: EL0 timer wake within 200 ms during file and network service.\n");
    return 0;
}
