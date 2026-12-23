#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define CHECK(value) \
    do { \
        if (!(value)) { \
            fprintf(stderr, "POSIX core line %d\n", __LINE__); \
            return 1; \
        } \
    } while (0)

int main(int argc, char **argv)
{
    CHECK(argc == 2);
    char bytes[16] = {0};
    int fd = open(argv[1], O_RDONLY);
    CHECK(fd >= 0 && read(fd, bytes, 5) == 5 && !memcmp(bytes, "hello", 5));
    CHECK(lseek(fd, 1, SEEK_SET) == 1 && read(fd, bytes, 4) == 4 && !memcmp(bytes, "ello", 4));
    CHECK(read(fd, bytes, 1) == 0 && !close(fd));
    struct timespec first, last;
    CHECK(!clock_gettime(CLOCK_MONOTONIC, &first) && !clock_gettime(CLOCK_MONOTONIC, &last));
    CHECK(last.tv_sec > first.tv_sec || (last.tv_sec == first.tv_sec && last.tv_nsec >= first.tv_nsec));
    puts("PASS: POSIX core file, seek, EOF and monotonic clock.");
    return 0;
}
