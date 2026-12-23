#include "user.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/mman.h>
#include <unistd.h>

#define CHECK(value) \
    do { \
        if (!(value)) { \
            printf("SDK POSIX failed at %d errno=%d\n", __LINE__, errno); \
            return 1; \
        } \
    } while (0)

int main(void)
{
    const char *path = "/tmp/sdk-posix";
    struct uos_entry info;
    CHECK(open("/tmp/sdk-absent", O_RDONLY) == -1 && errno == ENOENT);
    CHECK(close(-1) == -1 && errno == EBADF);
    FILE *file = fopen(path, "w+");
    CHECK(file && fputs("packet", file) >= 0 && ftell(file) == 6);
    CHECK(!uos_stat(path, &info) && info.bytes == 0);
    CHECK(!fflush(file) && !uos_stat(path, &info) && info.bytes == 6);
    char first;
    CHECK(!fseek(file, 0, SEEK_SET) && fread(&first, 1, 1, file) == 1 && first == 'p' && !fclose(file));

    int fd = open(path, O_RDWR);
    CHECK(fd >= 0);
    struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_len = 3};
    CHECK(!fcntl(fd, F_SETLK, &lock));
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) { return fcntl(fd, F_SETLK, &lock) == -1 && errno == EAGAIN ? 0 : 3; }
    CHECK(uos_wait((uint64_t)child) == 0);
    lock.l_type = F_UNLCK;
    CHECK(!fcntl(fd, F_SETLK, &lock) && !fsync(fd));

    volatile char *anonymous = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(anonymous != MAP_FAILED && anonymous[0] == 0);
    anonymous[0] = 'a';
    CHECK(msync((void *)anonymous, 4096, 0) == -1 && errno == EINVAL);
    CHECK(
        !mprotect((void *)anonymous, 4096, PROT_NONE) && uos_getcwd((void *)anonymous, 2) == UOS_EFAULT &&
        !munmap((void *)anonymous, 4096));

    volatile char *shared = mmap(NULL, 6, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    volatile char *private = mmap(NULL, 6, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    CHECK(shared != MAP_FAILED && private != MAP_FAILED && shared[0] == 'p' && private[0] == 'p');
  private
    [0] = 'z';
    shared[0] = 'P';
    CHECK(!msync((void *)shared, 6, MS_SYNC) && private[0] == 'z');
    CHECK(
        !mprotect((void *)private, 6, PROT_READ) && !munmap((void *)private, 6) && !munmap((void *)shared, 6) &&
        !lseek(fd, 0, SEEK_SET));
    char value = 0;
    CHECK(read(fd, &value, 1) == 1 && value == 'P' && !close(fd) && !unlink(path));
    printf("PASS: SDK POSIX buffering, errno, record locks, fsync and mapped aliases.\n");
    return 0;
}
