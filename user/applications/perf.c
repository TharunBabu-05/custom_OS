#include "libc.h"
#include "tcp_io.h"
#include "tls_net.h"

enum { PAGE=4096,COPY_BYTES=512*1024,COPIES=64,FAULT_PAGES=256,FORKS=24,
       IO_BYTES=256*1024,PACKET_BYTES=512,FSYNC_SAMPLES=12 };
static unsigned char block[4096],check[4096];

static bool result(const char *name,uint64_t amount,uint64_t start)
{
    int64_t elapsed=uos_time_us()-(int64_t)start;
    if (elapsed<=0) { return false; }
    printf("PERF {\"name\":\"%s\",\"amount\":%llu,\"us\":%llu}\n",name,
        (unsigned long long)amount,(unsigned long long)elapsed);
    return true;
}

static bool fork_bench(void)
{
    uint64_t total=0;
    for (unsigned i=0;i<FORKS;++i) {
        int64_t begin=uos_time_us();
        int64_t pid=uos_fork();
        if (!pid) { exit(0); }
        uint64_t elapsed=(uint64_t)(uos_time_us()-begin);
        if (pid<0 || uos_wait((uint64_t)pid)) { return false; }
        total+=elapsed;
    }
    printf("PERF {\"name\":\"fork\",\"amount\":%u,\"us\":%llu}\n",FORKS,(unsigned long long)total);
    return total!=0;
}

static unsigned char *arena(size_t bytes)
{
    int64_t base=uos_mmap(NULL,bytes,UOS_READ|UOS_WRITE,UOS_MAP_PRIVATE|UOS_MAP_ANON,0,0);
    return base<0 ? NULL : (void *)(uintptr_t)base;
}

static bool memory_bench(void)
{
    size_t bytes=FAULT_PAGES*PAGE;
    unsigned char *area=arena(bytes);
    if (!area) { return false; }
    volatile unsigned char *touch=area;
    uint64_t start=(uint64_t)uos_time_us();
    for (size_t at=0;at<bytes;at+=PAGE) { touch[at]=(unsigned char)(at/PAGE); }
    bool ok=result("page-fault",FAULT_PAGES,start);
    for (size_t at=0;ok && at<bytes;at+=PAGE) { ok=touch[at]==(unsigned char)(at/PAGE); }
    if (uos_munmap(area,bytes) || !ok) { return false; }
    area=arena(2*COPY_BYTES);
    if (!area) { return false; }
    unsigned char *dest=area+COPY_BYTES;
    memset(area,0x53,COPY_BYTES);
    memset(dest,0,COPY_BYTES);
    start=(uint64_t)uos_time_us();
    for (unsigned i=0;i<COPIES;++i) { memcpy(dest,area,COPY_BYTES); }
    ok=result("memcpy",COPY_BYTES*COPIES,start) && !memcmp(area,dest,COPY_BYTES);
    return !uos_munmap(area,2*COPY_BYTES) && ok;
}

static bool transfer(unsigned fd,bool reading,size_t count)
{
    size_t at=0;
    while (at<count) {
        size_t chunk=count-at<PACKET_BYTES ? count-at : PACKET_BYTES;
        int64_t n=reading ? uos_nfd_read(fd,check+at,chunk) : uos_nfd_write(fd,block+at,chunk);
        if (n==UOS_EAGAIN) {
            struct uos_poll_fd ready={.fd=fd,.events=reading ? UOS_EVENT_READ : UOS_EVENT_WRITE};
            if (uos_poll(&ready,1,5000)<=0) { return false; }
            continue;
        }
        if (n<=0 || n>(int64_t)chunk) { return false; }
        at+=(size_t)n;
    }
    return true;
}

static bool pipe_bench(void)
{
    int fd[2];
    if (uos_pipe(fd,0)) { return false; }
    int64_t child=uos_fork();
    if (!child) {
        bool ok=uos_nfd_close(fd[0])==0;
        for (size_t sent=0;ok && sent<IO_BYTES;sent+=sizeof(block)) { ok=transfer(fd[1],false,sizeof(block)); }
        exit(ok && !uos_nfd_close(fd[1]) ? 0 : 1);
    }
    bool ok=!uos_nfd_close(fd[1]) && child>0;
    uint64_t start=(uint64_t)uos_time_us();
    for (size_t received=0;ok && received<IO_BYTES;received+=sizeof(block)) {
        ok=transfer(fd[0],true,sizeof(check)) && !memcmp(block,check,sizeof(block));
    }
    bool measured=ok && result("pipe",IO_BYTES,start);
    bool closed=uos_nfd_close(fd[0])==0;
    bool reaped=child>0 && uos_wait((uint64_t)child)==0;
    return measured && closed && reaped;
}

static bool tcp_bench(const char *address,const char *port)
{
    struct uos_tcp_peer peer;
    if (!tls_net_peer(address,port,&peer)) { return false; }
    int64_t fd=uos_tcp_open(&peer);
    if (fd<0) { return false; }
    int64_t deadline=uos_time_ms()+60000;
    bool ok=tcp_wait_connected((uint64_t)fd,deadline)==0;
    uint64_t start=(uint64_t)uos_time_us();
    for (size_t sent=0;ok && sent<IO_BYTES;sent+=sizeof(block)) {
        ok=!tcp_write_all(fd,block,sizeof(block),deadline) &&
            !tcp_read_exact(fd,check,sizeof(check),deadline) && !memcmp(block,check,sizeof(block));
    }
    bool measured=ok && result("tcp",IO_BYTES,start);
    if (measured) {
        (void)uos_tcp_shutdown_write(fd);
        (void)uos_socket_wait(UOS_EVENT_TCP,fd,UOS_EVENT_FIN_ACK,1000);
    }
    return !uos_tcp_close(fd) && measured;
}

static bool sync_bench(const char *path)
{
    if (strncmp(path,"/data/",6) || !path[6]) { return false; }
    int64_t fd=uos_open(path,UOS_READ|UOS_WRITE|UOS_CREATE|UOS_EXCL);
    if (fd<0) { return false; }
    uint64_t total=0;
    bool ok=true;
    for (unsigned i=0;ok && i<FSYNC_SAMPLES;++i) {
        block[0]=(unsigned char)i;
        ok=uos_pwrite(fd,block,PACKET_BYTES,(i%8)*PACKET_BYTES)==PACKET_BYTES;
        int64_t start=uos_time_us();
        ok=ok && !uos_sync();
        total+=(uint64_t)(uos_time_us()-start);
    }
    if (ok) {
        ok=uos_pread(fd,check,PACKET_BYTES,((FSYNC_SAMPLES-1)%8)*PACKET_BYTES)==PACKET_BYTES &&
            !memcmp(block,check,PACKET_BYTES);
    }
    if (uos_close(fd)) { ok=false; }
    if (uos_remove(path,0) || uos_sync()) { ok=false; }
    if (ok && total) {
        printf("PERF {\"name\":\"extent-sync\",\"amount\":%u,\"us\":%llu}\n",FSYNC_SAMPLES,(unsigned long long)total);
    }
    return ok && total;
}

static bool sendfile_bench(const char *path,const char *host,const char *port)
{
    struct uos_file_info info;
    struct uos_tcp_peer peer;
    if (!tls_net_peer(host,port,&peer)) { return false; }
    int64_t file=uos_open(path,UOS_READ);
    if (file<0) { return false; }
    bool ok=!uos_fstat(file,&info) && info.bytes>0;
    int64_t socket=ok ? uos_nfd_tcp_open(&peer) : UOS_EBADF;
    int64_t start=uos_time_us();
    uint64_t offset=0;
    while (socket>=0 && ok && offset<info.bytes) {
        size_t bytes=info.bytes-offset<PACKET_BYTES ? (size_t)(info.bytes-offset) : PACKET_BYTES;
        int64_t sent=uos_sendfile((unsigned)socket,file,offset,bytes);
        if (sent==UOS_EAGAIN) {
            int64_t ready=uos_socket_wait(UOS_EVENT_FD,socket,UOS_EVENT_WRITE,1500);
            ok=ready>0 && (ready&UOS_EVENT_WRITE);
            continue;
        }
        if (sent<=0 || sent>(int64_t)bytes ||
            uos_pread(file,block,(size_t)sent,offset)!=sent) { ok=false;break; }
        for (size_t got=0;ok && got<(size_t)sent;) {
            size_t left=(size_t)sent-got;
            int64_t n=uos_nfd_read((unsigned)socket,check+got,left>512 ? 512 : left);
            if (n==UOS_EAGAIN) {
                int64_t ready=uos_socket_wait(UOS_EVENT_FD,socket,UOS_EVENT_READ,1500);
                ok=ready>0 && (ready&UOS_EVENT_READ);
            }
            else if (n<=0) { ok=false; }
            else { got+=(size_t)n; }
        }
        ok=ok && !memcmp(block,check,(size_t)sent);
        offset+=(uint64_t)sent;
    }
    if (socket>=0 && uos_nfd_close((unsigned)socket)) { ok=false; }
    if (uos_close(file)) { ok=false; }
    return ok && socket>=0 && result("sendfile-echo",offset,(uint64_t)start);
}

static bool ring_pipe_check(void)
{
    struct uos_ioring ring;
    int pipefd[2];
    char reply[4];
    const char *path="/tmp/perf-splice";
    if (uos_ioring_setup(&ring)<0 || uos_pipe(pipefd,0)<0) { return false; }
    struct uos_io_submission receive={
        .operation=UOS_IO_RECV,.handle=(unsigned)pipefd[0],.address=(uintptr_t)reply,.bytes=sizeof(reply)};
    ring.submission[ring.sq_tail++]=receive;
    if (uos_ioring_wait(&ring,1,5)!=UOS_ETIMEDOUT || ring.sq_head!=1 || ring.cq_tail!=1 ||
        ring.completion[ring.cq_head++].result!=UOS_ETIMEDOUT) { return false; }
    ring.submission[ring.sq_tail++]=receive;
    int64_t child=uos_fork();
    if (child<0) { return false; }
    if (!child) {
        (void)uos_sleep_ms(40);
        (void)uos_call2(UOS_SYS_EXIT,uos_nfd_write((unsigned)pipefd[1],"ring",4)==4 ? 0 : 1,0);
        return false;
    }
    if (uos_ioring_wait(&ring,1,1000)!=1 || ring.completion[ring.cq_head++].result!=4 ||
        memcmp(reply,"ring",4) || uos_wait((uint64_t)child)) { return false; }
    int64_t file=uos_nfd_open(path,UOS_READ|UOS_WRITE|UOS_CREATE|UOS_EXCL);
    if (file<0 || uos_nfd_write((unsigned)file,"file",4)!=4) { return false; }
    ring.submission[ring.sq_tail++]=(struct uos_io_submission){
        .operation=UOS_IO_SPLICE,.handle=(uint64_t)file,.file=(unsigned)pipefd[1],.bytes=4};
    ring.submission[ring.sq_tail++]=(struct uos_io_submission){
        .operation=UOS_IO_SPLICE,.handle=(unsigned)pipefd[0],.file=(uint64_t)file,.offset=4,.bytes=4};
    if (uos_ioring_wait(&ring,2,1000)!=2 || ring.completion[ring.cq_head++].result!=4 ||
        ring.completion[ring.cq_head++].result!=4 || uos_nfd_seek((unsigned)file,4,0)!=4 ||
        uos_nfd_read((unsigned)file,reply,4)!=4 || memcmp(reply,"file",4) ||
        uos_nfd_close((unsigned)file) || uos_nfd_close((unsigned)pipefd[0]) ||
        uos_nfd_close((unsigned)pipefd[1]) || uos_remove(path,0)) { return false; }
    uos_puts("PASS: blocking ring timeout, delayed pipe readiness and bidirectional file splice.\n");
    return true;
}

static bool ring_bench(const char *path)
{
    enum { PASSES=32,BYTES=32 };
    struct uos_ioring ring;
    unsigned char sample[UOS_IORING_ENTRIES][BYTES];
    int64_t file=uos_open(path,UOS_READ);
    if (file<0) { return false; }
    bool ok=uos_pread(file,check,BYTES,0)==BYTES && uos_ioring_setup(&ring)==UOS_IORING_ENTRIES;
    uint64_t start=(uint64_t)uos_time_us();
    for (unsigned i=0;ok && i<PASSES*UOS_IORING_ENTRIES;++i) {
        ok=uos_pread(file,sample[0],BYTES,0)==BYTES && !memcmp(sample[0],check,BYTES);
    }
    if (ok) { ok=result("pread",PASSES*UOS_IORING_ENTRIES,start); }
    /* Exercise both ring indices crossing UINT32_MAX in the first batch. */
    ring.sq_head=ring.sq_tail=ring.cq_head=ring.cq_tail=UINT32_MAX-7;
    start=(uint64_t)uos_time_us();
    for (unsigned pass=0;ok && pass<PASSES;++pass) {
        for (unsigned i=0;i<UOS_IORING_ENTRIES;++i) {
            unsigned index=ring.sq_tail++%UOS_IORING_ENTRIES;
            ring.submission[index]=(struct uos_io_submission){
                .tag=(uint64_t)pass*UOS_IORING_ENTRIES+i,.address=(uintptr_t)sample[i],
                .handle=(uint64_t)file,.bytes=BYTES,.operation=UOS_IO_PREAD};
        }
        ok=uos_ioring_wait(&ring,UOS_IORING_ENTRIES,1000)==UOS_IORING_ENTRIES &&
            ring.sq_head==ring.sq_tail;
        for (unsigned i=0;ok && i<UOS_IORING_ENTRIES;++i) {
            const struct uos_io_completion *entry=&ring.completion[ring.cq_head++%UOS_IORING_ENTRIES];
            ok=entry->tag==(uint64_t)pass*UOS_IORING_ENTRIES+i &&
                entry->result==BYTES && !memcmp(sample[i],check,BYTES);
        }
        ok=ok && ring.cq_head==ring.cq_tail;
    }
    if (ok) { ok=result("ioring-pread",PASSES*UOS_IORING_ENTRIES,start); }
    if (ok) {
        ring.submission[ring.sq_tail++%UOS_IORING_ENTRIES]=(struct uos_io_submission){
            .tag=99,.operation=UOS_IO_PREAD,.handle=(uint64_t)file,.address=(uintptr_t)&ring,.bytes=1};
        ring.cq_head=ring.cq_tail-UOS_IORING_ENTRIES;
        ok=uos_ioring_enter(&ring)==0 && ring.sq_tail-ring.sq_head==1;
        ring.cq_head=ring.cq_tail;
        ok=ok && uos_ioring_enter(&ring)==1 &&
            ring.completion[ring.cq_head%UOS_IORING_ENTRIES].tag==99 &&
            ring.completion[ring.cq_head%UOS_IORING_ENTRIES].result==UOS_EFAULT;
    }
    if (uos_close(file)) { ok=false; }
    if (ok) { uos_puts("PASS: ring completions, wraparound, full queue and buffer validation.\n"); }
    return ok && ring_pipe_check();
}

static bool splice_echo(const char *address,const char *port)
{
    struct uos_tcp_peer peer;
    struct uos_ioring ring;
    int tx[2],rx[2];
    char echoed;
    if (!tls_net_peer(address,port,&peer) || uos_pipe(tx,0)<0 || uos_pipe(rx,0)<0 ||
        uos_ioring_setup(&ring)<0 || uos_nfd_write((unsigned)tx[1],"E",1)!=1) { return false; }
    int64_t socket=uos_nfd_tcp_open(&peer);
    if (socket<0) { return false; }
    ring.submission[ring.sq_tail++]=(struct uos_io_submission){
        .operation=UOS_IO_SPLICE,.handle=(unsigned)tx[0],.file=(uint64_t)socket,.bytes=1};
    ring.submission[ring.sq_tail++]=(struct uos_io_submission){
        .operation=UOS_IO_SPLICE,.handle=(uint64_t)socket,.file=(unsigned)rx[1],.bytes=1};
    if (uos_ioring_wait(&ring,2,5000)!=2 || ring.completion[0].result!=1 ||
        ring.completion[1].result!=1 || uos_nfd_read((unsigned)rx[0],&echoed,1)!=1 ||
        echoed!='E' || uos_nfd_close((unsigned)socket)) { return false; }
    for (unsigned i=0;i<2;++i) {
        if (uos_nfd_close((unsigned)tx[i]) || uos_nfd_close((unsigned)rx[i])) { return false; }
    }
    uos_puts("PASS: blocking batch spliced a pipe to TCP and the echo back into a pipe.\n");
    return true;
}

static bool ucc_bench(const char *plain,const char *optimized)
{
    struct app_args sample[2]={0};
    const char *paths[]={plain,optimized};
    uint64_t elapsed[2]={0};
    for (unsigned i=0;i<2;++i) {
        size_t n=strlen(paths[i])+1;
        if (n>sizeof(sample[i].bytes)) { return false; }
        sample[i].count=1;sample[i].used=(unsigned)n;
        memcpy(sample[i].bytes,paths[i],n);
    }
    enum { REPEATS=5 };
    for (unsigned pass=0;pass<REPEATS;++pass) {
        for (unsigned j=0;j<2;++j) {
            unsigned i=(pass+j)&1;
            int64_t start=uos_time_us();
            int64_t pid=uos_spawn_ex(&sample[i],8,NULL,0);
            if (pid<0 || uos_wait((uint64_t)pid)!=0) { return false; }
            int64_t amount=uos_time_us()-start;
            if (amount<=0) { return false; }
            elapsed[i]+=(uint64_t)amount;
        }
    }
    printf("PERF ucc baseline_us=%llu optimized_us=%llu samples=%u ratio=%llu%%\n",
           (unsigned long long)(elapsed[0]/REPEATS),(unsigned long long)(elapsed[1]/REPEATS),REPEATS,
           (unsigned long long)(elapsed[1]*100/elapsed[0]));
    return true;
}

int app_main(void)
{
    char mode[16],first[128],second[128],third[16];
    unsigned argc=uos_argc();
    for (size_t i=0;i<sizeof(block);++i) { block[i]=(unsigned char)(i*17+9); }
    bool ok;
    if (argc==1) { ok=fork_bench() && memory_bench() && pipe_bench(); }
    else if (argc==3 && uos_arg(1,mode,sizeof(mode))>0 && !strcmp(mode,"sync") &&
             uos_arg(2,first,sizeof(first))>0) { ok=sync_bench(first); }
    else if (argc==3 && uos_arg(1,mode,sizeof(mode))>0 && !strcmp(mode,"ring") &&
             uos_arg(2,first,sizeof(first))>0) { ok=ring_bench(first); }
    else if (argc==5 && uos_arg(1,mode,sizeof(mode))>0 && !strcmp(mode,"sendfile") &&
             uos_arg(2,first,sizeof(first))>0 && uos_arg(3,second,sizeof(second))>0 &&
             uos_arg(4,third,sizeof(third))>0) { ok=sendfile_bench(first,second,third); }
    else if (argc==4 && uos_arg(1,mode,sizeof(mode))>0 && !strcmp(mode,"tcp") &&
             uos_arg(2,first,sizeof(first))>0 && uos_arg(3,second,sizeof(second))>0) { ok=tcp_bench(first,second); }
    else if (argc==4 && uos_arg(1,mode,sizeof(mode))>0 && !strcmp(mode,"splice") &&
             uos_arg(2,first,sizeof(first))>0 && uos_arg(3,second,sizeof(second))>0) { ok=splice_echo(first,second); }
    else if (argc==4 && uos_arg(1,mode,sizeof(mode))>0 && !strcmp(mode,"ucc") &&
             uos_arg(2,first,sizeof(first))>0 && uos_arg(3,second,sizeof(second))>0) { ok=ucc_bench(first,second); }
    else { uos_puts("Usage: perf [sync /data/NEWFILE | ring FILE | sendfile FILE ADDRESS PORT | tcp ADDRESS PORT | splice ADDRESS PORT | ucc BASELINE OPTIMIZED]\n");return 2; }
    if (!ok) { uos_puts("perf: measurement or data verification failed\n"); }
    return ok ? 0 : 1;
}
