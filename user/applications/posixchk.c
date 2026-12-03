#include <errno.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

static volatile sig_atomic_t handled;
static void handler(int signal) { if (signal==SIGUSR1) { ++handled; } }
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

int main(int argc,char **argv)
{
    if (argc==2) {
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
    return 0;
}
