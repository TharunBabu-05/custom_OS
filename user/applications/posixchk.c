#include <errno.h>
#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <spawn.h>
#include <time.h>
#include <unistd.h>
#include "user.h"

struct libc_worker { FILE *stream;int value;int pipe_write; };
static int exercise_libc(void *argument)
{
    const struct libc_worker *job=argument;
    errno=job->value;
    if (job->pipe_write>=0 && write(job->pipe_write,(const char *)&job->value,1)!=1) { return 5; }
    for (unsigned i=0;i<32;++i) {
        char *p=malloc(32+i);
        if (!p) { return 1; }
        memset(p,job->value,32+i);
        char *q=realloc(p,64+i);
        if (!q || q[31]!=job->value) { return 2; }
        free(q);
        if (fprintf(job->stream,"%c\n",job->value)!=2 || errno!=job->value) { return 3; }
        (void)uos_yield();
    }
    return printf("libc worker %c complete\n",job->value)<0 ? 4 : 0;
}

static int thread_libc(void)
{
    FILE *stream=fopen("/tmp/thread-libc","w+");
    int thread_pipe[2]={-1,-1};
    if (!stream || pipe(thread_pipe)) { return 21; }
    struct libc_worker jobs[2]={{stream,'A',thread_pipe[1]},{stream,'B',-1}};
    errno=7;
    int64_t first=uos_thread_create(exercise_libc,&jobs[0],0);
    int64_t second=uos_thread_create(exercise_libc,&jobs[1],(uintptr_t)&jobs[1]);
    int64_t a_status=first>0 ? uos_thread_join((uint64_t)first) : first;
    int64_t b_status=second>0 ? uos_thread_join((uint64_t)second) : second;
    char pipe_byte=0;
    if (a_status || b_status || errno!=7 || read(thread_pipe[0],&pipe_byte,1)!=1 || pipe_byte!='A' ||
        close(thread_pipe[0]) || close(thread_pipe[1]) || fflush(stream) || fseek(stream,0,SEEK_SET)) {
        printf("FAIL: libc worker results %lld/%lld, main errno %d\n",(long long)a_status,(long long)b_status,errno);
        return 22;
    }
    char bytes[128];
    unsigned a=0,b=0;
    if (fread(bytes,1,sizeof(bytes),stream)!=sizeof(bytes)) { return 23; }
    for (unsigned i=0;i<sizeof(bytes);i+=2) {
        a+=bytes[i]=='A';b+=bytes[i]=='B';
        if (bytes[i+1]!='\n') { return 24; }
    }
    if (a!=32 || b!=32 || fclose(stream) || uos_remove("/tmp/thread-libc",0)) { return 25; }
    puts("PASS: concurrent malloc, realloc, printf and buffered stream writes with thread-local errno.");
    return 0;
}

static int extent_owner(bool owner)
{
    struct uos_login login={.bytes=10,.password="track-test"};
    strcpy(login.name,owner ? "extentowner" : "extentpeer");
    if (uos_call2(UOS_SYS_CREDENTIALS,UOS_CREDENTIAL_LOGIN,(uintptr_t)&login)) { return 40; }
    const char *dir="/data/owned-check",*original="/data/owned-check/private",*renamed="/data/owned-check/renamed";
    if (owner) {
        if (uos_mkdir(dir) || uos_vfs_control(UOS_VFS_CHMOD,dir,0750,0)) { return 41; }
        int fd=open(original,O_CREAT|O_EXCL|O_WRONLY,0600);
        if (fd<0 || write(fd,"data",4)!=4 || fsync(fd) || fdatasync(fd) || close(fd) || uos_rename(original,renamed)) { return 42; }
        if (fsync(fd)!=-1 || errno!=EBADF) { return 42; }
        struct stat info;
        if (stat(renamed,&info) || info.st_uid!=70001 || info.st_gid!=80001 || (info.st_mode&0777)!=0600) {
            return 44;
        }
        puts("PASS: authenticated owner created and renamed a private v6 file.");
    } else {
        if (open(renamed,O_RDONLY)!=-1 || errno!=EACCES || uos_remove(renamed,0)!=UOS_EACCES ||
            uos_rename(renamed,"/data/stolen")!=UOS_EACCES) { return 43; }
        puts("PASS: non-owner denied v6 open, unlink and rename.");
    }
    return 0;
}

static volatile sig_atomic_t handled;
static void handler(int signal) { if (signal==SIGUSR1 || signal==SIGALRM) { ++handled; } }
static bool check_rights(void)
{
    int receive=socket(AF_UNIX,SOCK_DGRAM,0),send=socket(AF_UNIX,SOCK_DGRAM,0);
    struct sockaddr_un address={.sun_family=AF_UNIX,.sun_path="/tmp/posix-rights"};
    int way[2];
    if (receive<0 || send<0 || bind(receive,(const struct sockaddr *)&address,sizeof(address)) ||
        connect(send,(const struct sockaddr *)&address,sizeof(address)) || pipe(way)) { return false; }
    int file=open("/boot/HELLO.ELF",O_RDONLY);
    if (file<0) { return false; }
    _Alignas(struct cmsghdr) unsigned char buffer[CMSG_SPACE(2*sizeof(int))]={0};
    char byte='M';
    struct iovec iov={.iov_base=&byte,.iov_len=1};
    struct msghdr message={.msg_iov=&iov,.msg_iovlen=1,.msg_control=buffer,.msg_controllen=sizeof(buffer)};
    struct cmsghdr *cmsg=CMSG_FIRSTHDR(&message);
    *cmsg=(struct cmsghdr){CMSG_LEN(2*sizeof(int)),SOL_SOCKET,SCM_RIGHTS};
    int original[2]={way[0],file};
    memcpy(CMSG_DATA(cmsg),original,sizeof(original));
    if (sendmsg(send,&message,0)!=1 || close(file) || close(way[0]) ||
        write(way[1],"P",1)!=1 || close(way[1]) || close(send)) { return false; }
    byte=0;
    if (recvmsg(receive,&message,MSG_CMSG_CLOEXEC)!=1 || byte!='M' || message.msg_flags) { return false; }
    cmsg=CMSG_FIRSTHDR(&message);
    if (!cmsg || cmsg->cmsg_type!=SCM_RIGHTS || cmsg->cmsg_len!=CMSG_LEN(sizeof(original))) { return false; }
    int transferred[2];memcpy(transferred,CMSG_DATA(cmsg),sizeof(transferred));
    return read(transferred[0],&byte,1)==1 && byte=='P' && read(transferred[0],&byte,1)==0 &&
        read(transferred[1],&byte,1)==1 && byte==0x7f && !close(transferred[0]) && !close(transferred[1]) && !close(receive);
}

static int portable_runtime(void)
{
    char original[256],cwd[1024],small[1]={'!'};
    if (!getcwd(original,sizeof(original)) || chdir("/boot") ||
        getcwd(cwd,sizeof(cwd))!=cwd || strcmp(cwd,"/boot") ||
        getcwd(small,sizeof(small)) || errno!=ERANGE || small[0]!='!' ||
        getcwd(cwd,0) || errno!=EINVAL || !getcwd(cwd,6) || chdir(original)) { return 50; }
    DIR *dir=opendir("/boot");
    if (!dir) { return 51; }
    struct dirent *entry=readdir(dir);
    if (!entry || !entry->d_name[0]) { return 51; }
    char first[256];strcpy(first,entry->d_name);
    rewinddir(dir);entry=readdir(dir);
    if (!entry || strcmp(first,entry->d_name) || closedir(dir)) { return 51; }
    if (opendir("")!=NULL || errno!=ENOENT ||
        dup3(-1,-1,0)!=-1 || errno!=EBADF || dup2(-1,0)!=-1 || errno!=EBADF ||
        close(-1)!=-1 || errno!=EBADF || lseek(-1,0,SEEK_SET)!=-1 || errno!=EBADF ||
        fsync(-1)!=-1 || errno!=EBADF || listen(-1,1)!=-1 || errno!=EBADF ||
        bind(-1,NULL,0)!=-1 || errno!=EBADF || connect(-1,NULL,0)!=-1 || errno!=EBADF) { return 52; }
    if (strcmp(strerror(ECANCELED),"Operation canceled") || strcmp(strerror(EDEADLK),"Resource deadlock") ||
        strcmp(strerror(EOWNERDEAD),"Owner died") || UOS_ESTOPPED==UOS_EDEADLK) { return 52; }
    int stat_fd=open("/boot/HELLO.ELF",O_RDONLY);
    struct uos_file_info finfo={0};
    if (stat_fd<0 || uos_nfd_fstat((unsigned)stat_fd,&finfo) || !finfo.bytes ||
        uos_nfd_fstat(UOS_NUMBERED_FD_MAX,&finfo)!=UOS_EBADF || close(stat_fd)) { return 52; }
    if (chmod(NULL,0)!=-1 || errno!=EFAULT || chown(NULL,0,0)!=-1 || errno!=EFAULT ||
        link(NULL,"/tmp/a")!=-1 || errno!=EFAULT || symlink("a",NULL)!=-1 || errno!=EFAULT ||
        readlink(NULL,cwd,sizeof(cwd))!=-1 || errno!=EFAULT || unlink(NULL)!=-1 || errno!=EFAULT ||
        strcmp(strerror(EXDEV),"Cross-device operation") || strcmp(strerror(EISDIR),"Is a directory")) { return 52; }
    int fds[2];
    if (pipe2(fds,O_CREAT)!=-1 || errno!=EINVAL || pipe2(fds,O_CLOEXEC) ||
        dup3(fds[0],fds[0],0)!=-1 || errno!=EINVAL || dup3(fds[0],15,O_CLOEXEC)!=15 ||
        write(fds[1],"A",1)!=1 || read(15,cwd,1)!=1 || cwd[0]!='A') { return 53; }
    char read_fd[16],write_fd[16];
    snprintf(read_fd,sizeof(read_fd),"%d",fds[0]);snprintf(write_fd,sizeof(write_fd),"%d",fds[1]);
    char *args[]={"posixchk","cloexec",read_fd,write_fd,NULL};
    pid_t child=-1;int status;
    errno=ERANGE;
    if (posix_spawn(&child,"/boot/POSIXCHK.ELF",NULL,NULL,args,NULL) || errno!=ERANGE ||
        waitpid(child,&status,0)!=child || !WIFEXITED(status) || WEXITSTATUS(status)!=0 ||
        close(fds[0]) || close(fds[1]) || close(15)) { return 54; }
    child=-1;errno=ERANGE;
    if (posix_spawn(&child,"/boot/NOFILE.ELF",NULL,NULL,args,NULL)!=ENOENT || child!=-1 || errno!=ERANGE) { return 55; }
    struct timespec resolution,before,after;
    if (clock_getres(CLOCK_MONOTONIC,&resolution) || resolution.tv_sec || resolution.tv_nsec!=1000000L ||
        clock_getres(CLOCK_REALTIME,&resolution) || resolution.tv_sec!=1 || resolution.tv_nsec ||
        clock_getres(-1,NULL)!=-1 || errno!=EINVAL || sleep(0) || clock_gettime(CLOCK_MONOTONIC,&before) ||
        usleep(20000) || clock_gettime(CLOCK_MONOTONIC,&after) ||
        (after.tv_sec-before.tv_sec)*1000000000LL+after.tv_nsec-before.tv_nsec<19000000LL) { return 56; }
    struct sigaction alarm={.sa_handler=handler};
    sig_atomic_t previous=handled;
    int64_t timer=uos_timer_open();
    if (timer<0 || sigaction(SIGALRM,&alarm,NULL) || uos_timer_notify((uint64_t)timer,true) ||
        uos_timer_arm((uint64_t)timer,100,0)) { return 58; }
    unsigned remaining=sleep(2);
    if (!remaining || remaining>2 || errno!=EINTR || handled!=previous+1 || uos_timer_close((uint64_t)timer)) { return 58; }
    puts("PASS: POSIX cwd, directory streams, path errors, CLOEXEC, spawn and timing.");
    return 0;
}

int main(int argc,char **argv)
{
    if (argc==4 && !strcmp(argv[1],"cloexec")) {
        if (close(atoi(argv[2]))!=-1 || errno!=EBADF || close(atoi(argv[3]))!=-1 || errno!=EBADF ||
            close(15)!=-1 || errno!=EBADF) { return 57; }
        return 0;
    }
    if (argc==2) {
        if (!strcmp(argv[1],"threads")) { return thread_libc(); }
        if (!strcmp(argv[1],"owner")) { return extent_owner(true); }
        if (!strcmp(argv[1],"peer")) { return extent_owner(false); }
        struct sigaction action;
        char byte;
        int fd=atoi(argv[1]);
        if (strcmp(argv[0],"replacement") || !getenv("INHERITED") || strcmp(getenv("INHERITED"),"yes") ||
            sigaction(SIGUSR1,NULL,&action) || action.sa_handler!=SIG_DFL ||
            read(fd,&byte,1)!=1 || byte!='B' || read(fd,&byte,1)!=0 || close(fd)) { return 31; }
        return 7;
    }
    cpu_set_t cpus;
    if (sched_getaffinity(0,sizeof(cpus),&cpus) || !CPU_ISSET(0,&cpus)) { return 10; }
    CPU_ZERO(&cpus);CPU_SET(0,&cpus);
    if (sched_setaffinity(0,sizeof(cpus),&cpus) || sched_getaffinity(0,sizeof(cpus),&cpus) || cpus.bits!=1) { return 11; }
    struct sigaction action={.sa_handler=handler};
    if (sigaction(SIGUSR1,&action,NULL) || raise(SIGUSR1) || handled!=1 ||
        raise(SIGUSR1) || handled!=2) { return 2; }
    if (!check_rights()) { return 9; }
    struct stat info;
    int file=open("/boot/HELLO.ELF",O_RDONLY), descriptors[2];
    char byte;
    struct flock record={.l_type=F_RDLCK,.l_whence=SEEK_SET,.l_len=8};
    if (file<0 || stat("/boot/HELLO.ELF",&info) || !S_ISREG(info.st_mode) ||
        read(file,&byte,1)!=1 || byte!=0x7f || flock(file,LOCK_SH|LOCK_NB) ||
        fcntl(file,F_SETLK,&record) || flock(file,LOCK_UN) || close(file) || pipe(descriptors)) { return 3; }
    pid_t child=fork();
    if (child<0) { return 4; }
    if (!child) {
        if (close(descriptors[1]) || read(descriptors[0],&byte,1)!=1 || byte!='A' ||
            raise(SIGUSR1) || handled!=3) { _exit(5); }
        char fd[16];
        snprintf(fd,sizeof(fd),"%d",descriptors[0]);
        char *args[]={"replacement",fd,NULL},*env[]={"INHERITED=yes",NULL};
        execve("/boot/POSIXCHK.ELF",args,env);
        _exit(6);
    }
    int status;
    if (close(descriptors[0]) || waitpid(child,&status,WNOHANG)!=0 ||
        write(descriptors[1],"AB",2)!=2 || close(descriptors[1]) ||
        waitpid(-1,&status,0)!=child || !WIFEXITED(status) || WEXITSTATUS(status)!=7 ||
        waitpid(child,&status,0)!=-1 || errno!=ECHILD) { return 8; }
    puts("PASS: POSIX signal return, descriptor I/O, pipe, fork, execve and waitpid.");
    puts("PASS: POSIX SCM_RIGHTS carries a pipe and a file in one message.");
    puts("PASS: POSIX flock and fcntl advisory locking.");
    return portable_runtime();
}
