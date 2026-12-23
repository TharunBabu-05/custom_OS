#define _POSIX_C_SOURCE 200809L
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <spawn.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK(value) \
    do { \
        if (!(value)) { \
            fprintf(stderr, "POSIX line %d errno=%d\n", __LINE__, errno); \
            return 1; \
        } \
    } while (0)

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "child")) { return 23; }
    CHECK(argc == 3);
    char *child_args[] = {argv[1], "child", NULL};
    char *child_env[] = {"MODE=portable", NULL};
    pid_t child;
    int status;
    CHECK(!posix_spawn(&child, argv[1], NULL, NULL, child_args, child_env));
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 23);
    CHECK(posix_spawn(&child, "/missing-posix-fixture", NULL, NULL, child_args, child_env) == ENOENT);
    puts("PASS: POSIX spawn, exec error and wait status.");

    CHECK(!chdir(argv[2]));
    struct stat metadata;
    CHECK(!fstatat(AT_FDCWD, "payload", &metadata, 0) && S_ISREG(metadata.st_mode) && metadata.st_size == 5);
    CHECK(!fstatat(AT_FDCWD, ".", &metadata, AT_SYMLINK_NOFOLLOW) && S_ISDIR(metadata.st_mode));
    puts("PASS: POSIX relative file metadata.");
    DIR *dir = opendir(".");
    CHECK(dir);
    CHECK(!chdir(".."));
    for (int pass = 0; pass < 2; ++pass) {
        struct dirent *entry;
        int found = 0;
        errno = 0;
        while ((entry = readdir(dir))) {
            if (!strcmp(entry->d_name, "payload")) { ++found; }
        }
        CHECK(found == 1 && !errno);
        rewinddir(dir);
    }
    CHECK(!closedir(dir));
    puts("PASS: POSIX directory stream and rewind.");

    struct timespec start, end, delay = {0, 20000000};
    CHECK(!clock_gettime(CLOCK_MONOTONIC, &start) && !nanosleep(&delay, NULL));
    CHECK(
        !clock_gettime(CLOCK_MONOTONIC, &end) &&
        (end.tv_sec - start.tv_sec) * 1000000000LL + end.tv_nsec - start.tv_nsec >= 19000000);
    CHECK(!clock_gettime(CLOCK_REALTIME, &end) && end.tv_sec > 1600000000);
    puts("PASS: POSIX monotonic, UTC and sleep.");
    return 0;
}
