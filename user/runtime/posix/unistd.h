#ifndef OUROS_UNISTD_H
#define OUROS_UNISTD_H
#include <sys/types.h>
#define STDIN_FILENO 0
#define STDOUT_FILENO 1
#define STDERR_FILENO 2
#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2
extern char **environ;
int chdir(const char *);
char *getcwd(char *, size_t);
ssize_t read(int, void *, size_t);
ssize_t write(int, const void *, size_t);
off_t lseek(int, off_t, int);
int close(int);
int isatty(int);
int fsync(int);
int fdatasync(int);
int dup2(int, int);
int dup3(int, int, int);
int pipe(int[2]);
int pipe2(int[2], int);
unsigned sleep(unsigned);
int usleep(unsigned);
int link(const char *, const char *);
int symlink(const char *, const char *);
ssize_t readlink(const char *, char *, size_t);
int chown(const char *, uid_t, gid_t);
/* Real, effective and saved IDs and supplementary groups (task 549). */
uid_t getuid(void);
uid_t geteuid(void);
gid_t getgid(void);
gid_t getegid(void);
int setresuid(uid_t, uid_t, uid_t);
int getresuid(uid_t *, uid_t *, uid_t *);
int setresgid(gid_t, gid_t, gid_t);
int getresgid(gid_t *, gid_t *, gid_t *);
int setuid(uid_t);
int setgid(gid_t);
int seteuid(uid_t);
int setegid(gid_t);
int setgroups(size_t, const gid_t *);
int getgroups(int, gid_t *);
int unlink(const char *);
pid_t getpid(void);
/* Sessions and process groups (task 574). */
pid_t setsid(void);
int setpgid(pid_t pid, pid_t pgid);
pid_t getpgid(pid_t pid);
pid_t getpgrp(void);
pid_t getsid(pid_t pid);
int tcsetpgrp(int fd, pid_t pgrp);
pid_t tcgetpgrp(int fd);
pid_t fork(void);
int execve(const char *, char *const[], char *const[]);
_Noreturn void _exit(int);
/* Sizes shared memory objects (task 578); other descriptors get EINVAL. */
int ftruncate(int fd, off_t length);
#endif
