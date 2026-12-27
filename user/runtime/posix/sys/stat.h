#ifndef OUROS_SYS_STAT_H
#define OUROS_SYS_STAT_H
#include <sys/types.h>
struct stat {
    mode_t st_mode;
    off_t st_size;
    uint64_t st_ino, st_nlink, st_ctime, st_mtime;
    uint32_t st_uid, st_gid;
};
#define S_IFMT 0170000
#define S_IFREG 0100000
#define S_IFDIR 0040000
#define S_IFLNK 0120000
#define S_IFCHR 0020000
#define S_IFBLK 0060000
#define S_ISREG(mode) (((mode) & S_IFMT) == S_IFREG)
#define S_ISDIR(mode) (((mode) & S_IFMT) == S_IFDIR)
#define S_ISLNK(mode) (((mode) & S_IFMT) == S_IFLNK)
#define S_ISCHR(mode) (((mode) & S_IFMT) == S_IFCHR)
#define S_ISBLK(mode) (((mode) & S_IFMT) == S_IFBLK)
int stat(const char *, struct stat *);
int lstat(const char *, struct stat *);
int fstatat(int, const char *, struct stat *, int);
int fstat(int, struct stat *);
int chmod(const char *, mode_t);
mode_t umask(mode_t);
#endif
