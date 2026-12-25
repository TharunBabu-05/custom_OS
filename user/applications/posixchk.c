#include <errno.h>
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/ioctl.h>
#include <sys/select.h>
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
#include <termios.h>
#include <unistd.h>
#include "user.h"

struct libc_worker {
    FILE *stream;
    int value;
    int pipe_write;
};
static pthread_mutex_t test_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t test_changed = PTHREAD_COND_INITIALIZER;
static pthread_once_t test_once = PTHREAD_ONCE_INIT;
static pthread_rwlock_t test_rwlock = PTHREAD_RWLOCK_INITIALIZER;
static unsigned once_count, threads_done;

static void count_once(void) { ++once_count; }

static void *pthread_worker(void *argument)
{
    if (pthread_once(&test_once, count_once) || pthread_rwlock_wrlock(&test_rwlock) ||
        pthread_rwlock_unlock(&test_rwlock) || pthread_mutex_lock(&test_lock)) {
        return NULL;
    }
    ++threads_done;
    (void)pthread_cond_signal(&test_changed);
    (void)pthread_mutex_unlock(&test_lock);
    return argument;
}

static int pthread_checks(void)
{
    pthread_t first, second;
    int value = 42;
    void *returned = NULL;
    if (pthread_mutex_lock(&test_lock) || pthread_mutex_trylock(&test_lock) != EBUSY ||
        pthread_create(&first, NULL, pthread_worker, &value) || pthread_create(&second, NULL, pthread_worker, &value) ||
        pthread_detach(second)) {
        return 26;
    }
    while (threads_done != 2) {
        if (pthread_cond_wait(&test_changed, &test_lock)) { return 27; }
    }
    if (pthread_mutex_unlock(&test_lock) || pthread_join(first, &returned) || returned != &value || once_count != 1 ||
        pthread_join(second, NULL) != ESRCH || pthread_rwlock_rdlock(&test_rwlock) ||
        pthread_rwlock_unlock(&test_rwlock)) {
        return 28;
    }
    puts("PASS: pthread creation, pointer join, detach, mutex, condition, rwlock and once.");
    return 0;
}

static int poll_checks(void)
{
    int fds[2];
    if (pipe(fds)) { return 29; }
    struct pollfd rows[] = {{fds[0], POLLIN, 0}, {fds[1], POLLOUT, 0}, {-1, POLLIN, 0}, {FD_SETSIZE, POLLIN, 0}};
    if (poll(rows, 4, 0) != 2 || rows[0].revents || rows[1].revents != POLLOUT || rows[2].revents ||
        rows[3].revents != POLLNVAL || write(fds[1], "x", 1) != 1) {
        return 29;
    }
    fd_set set;
    FD_ZERO(&set);
    FD_SET(fds[0], &set);
    struct timeval timeout = {0};
    if (select(fds[0] + 1, &set, NULL, NULL, &timeout) != 1 || !FD_ISSET(fds[0], &set) || close(fds[1])) { return 29; }
    struct timespec immediate = {0};
    if (ppoll(rows, 1, &immediate, NULL) != 1 || !(rows[0].revents & POLLIN) || close(fds[0]) ||
        poll(rows, 1, 0) != 1 || rows[0].revents != POLLNVAL) {
        return 29;
    }
    puts("PASS: POSIX poll, ppoll and select distinguish readiness, EOF and invalid descriptors.");
    return 0;
}

static int tty_checks(void)
{
    struct termios saved, raw, observed;
    struct winsize size;
    if (!isatty(STDIN_FILENO) || tcgetattr(STDIN_FILENO, &saved) || ioctl(STDIN_FILENO, TIOCGWINSZ, &size) ||
        !size.ws_row || !size.ws_col) {
        return 30;
    }
    cfmakeraw(&raw);
    if (tcsetattr(STDIN_FILENO, TCSANOW, &raw)) { return 30; }
    int error = tcgetattr(STDIN_FILENO, &observed);
    if (tcsetattr(STDIN_FILENO, TCSANOW, &saved) || error || observed.c_lflag || observed.c_oflag ||
        observed.c_cc[VMIN] != 1 || observed.c_cc[VTIME]) {
        return 30;
    }
    int fd = open("/boot/HELLO.ELF", O_RDONLY);
    if (fd < 0 || isatty(fd) || errno != ENOTTY || close(fd)) { return 30; }
    puts("PASS: POSIX tty mode round trip, window size and file rejection.");
    return 0;
}
static int exercise_libc(void *argument)
{
    const struct libc_worker *job = argument;
    char path[] = "/tmp/thread-file-A";
    path[sizeof(path) - 2] = (char)job->value;
    errno = job->value;
    if (job->pipe_write >= 0 && write(job->pipe_write, (const char *)&job->value, 1) != 1) { return 5; }
    for (unsigned i = 0; i < 32; ++i) {
        char *p = malloc(32 + i);
        if (!p) { return 1; }
        memset(p, job->value, 32 + i);
        char *q = realloc(p, 64 + i);
        if (!q || q[31] != job->value) { return 2; }
        free(q);
        if (fprintf(job->stream, "%c\n", job->value) != 2 || errno != job->value) { return 3; }
        FILE *private_stream = fopen(path, "w+");
        char byte = (char)job->value, readback = 0;
        if (!private_stream || fwrite(&byte, 1, 1, private_stream) != 1 || fseek(private_stream, 0, SEEK_SET) ||
            fread(&readback, 1, 1, private_stream) != 1 || readback != byte || fclose(private_stream) ||
            strcmp(strerror(EINVAL), "Invalid argument") || errno != job->value) {
            return 6;
        }
        (void)uos_yield();
    }
    return printf("libc worker %c complete\n", job->value) < 0 ? 4 : 0;
}

static int thread_libc(void)
{
    FILE *stream = fopen("/tmp/thread-libc", "w+");
    int thread_pipe[2] = {-1, -1};
    if (!stream || pipe(thread_pipe)) { return 21; }
    struct libc_worker jobs[2] = {{stream, 'A', thread_pipe[1]}, {stream, 'B', -1}};
    errno = 7;
    int64_t first = uos_thread_create(exercise_libc, &jobs[0], 0);
    int64_t second = uos_thread_create(exercise_libc, &jobs[1], (uintptr_t)&jobs[1]);
    int64_t a_status = first > 0 ? uos_thread_join((uint64_t)first) : first;
    int64_t b_status = second > 0 ? uos_thread_join((uint64_t)second) : second;
    char pipe_byte = 0;
    if (a_status || b_status || errno != 7 || read(thread_pipe[0], &pipe_byte, 1) != 1 || pipe_byte != 'A' ||
        close(thread_pipe[0]) || close(thread_pipe[1]) || fflush(stream) || fseek(stream, 0, SEEK_SET)) {
        printf("FAIL: libc worker results %lld/%lld, main errno %d\n", (long long)a_status, (long long)b_status, errno);
        return 22;
    }
    char bytes[128];
    unsigned a = 0, b = 0;
    if (fread(bytes, 1, sizeof(bytes), stream) != sizeof(bytes)) { return 23; }
    for (unsigned i = 0; i < sizeof(bytes); i += 2) {
        a += bytes[i] == 'A';
        b += bytes[i] == 'B';
        if (bytes[i + 1] != '\n') { return 24; }
    }
    if (a != 32 || b != 32 || fclose(stream) || uos_remove("/tmp/thread-libc", 0) ||
        uos_remove("/tmp/thread-file-A", 0) || uos_remove("/tmp/thread-file-B", 0)) {
        return 25;
    }
    puts("PASS: concurrent malloc, realloc, printf and buffered stream writes with thread-local errno.");
    return pthread_checks();
}

static int extent_owner(bool owner)
{
    struct uos_login login = {.bytes = 10, .password = "track-test"};
    (void)strlcpy(login.name, owner ? "extentowner" : "extentpeer", sizeof(login.name));
    if (uos_call2(UOS_SYS_CREDENTIALS, UOS_CREDENTIAL_LOGIN, (uintptr_t)&login)) { return 40; }
    const char *dir = "/data/owned-check", *original = "/data/owned-check/private",
               *renamed = "/data/owned-check/renamed";
    if (owner) {
        if (uos_mkdir(dir) || uos_vfs_control(UOS_VFS_CHMOD, dir, 0750, 0)) { return 41; }
        int fd = open(original, O_CREAT | O_EXCL | O_WRONLY, 0600);
        if (fd < 0 || write(fd, "data", 4) != 4 || fsync(fd) || fdatasync(fd) || close(fd) ||
            uos_rename(original, renamed)) {
            return 42;
        }
        if (fsync(fd) != -1 || errno != EBADF) { return 42; }
        struct stat info;
        if (stat(renamed, &info) || info.st_uid != 70001 || info.st_gid != 80001 || (info.st_mode & 0777) != 0600) {
            return 44;
        }
        puts("PASS: authenticated owner created and renamed a private v6 file.");
    } else {
        if (open(renamed, O_RDONLY) != -1 || errno != EACCES || uos_remove(renamed, 0) != UOS_EACCES ||
            uos_rename(renamed, "/data/stolen") != UOS_EACCES) {
            return 43;
        }
        puts("PASS: non-owner denied v6 open, unlink and rename.");
    }
    return 0;
}

static volatile sig_atomic_t handled;
static void handler(int signal)
{
    if (signal == SIGUSR1 || signal == SIGALRM) { ++handled; }
}
static int suspend_checks(void)
{
    const struct sigaction action = {.sa_handler = handler};
    sigset_t blocked = 0, empty = 0, previous = 0, observed = 0;
    if (sigaddset(&blocked, SIGUSR1) || sigaddset(&blocked, SIGALRM) || sigaction(SIGUSR1, &action, NULL) ||
        sigaction(SIGALRM, &action, NULL) || sigprocmask(SIG_BLOCK, &blocked, &previous) || raise(SIGUSR1) || handled ||
        sigsuspend(&empty) != -1 || errno != EINTR || handled != 1 || sigprocmask(SIG_SETMASK, NULL, &observed) ||
        observed != (previous | blocked)) {
        return 32;
    }
    int64_t timer = uos_timer_open();
    if (timer < 0 || uos_timer_notify((uint64_t)timer, true) || uos_timer_arm((uint64_t)timer, 100, 0) ||
        sigsuspend(&empty) != -1 || errno != EINTR || handled != 2 || sigprocmask(SIG_SETMASK, NULL, &observed) ||
        observed != (previous | blocked) || uos_timer_close((uint64_t)timer) ||
        sigprocmask(SIG_SETMASK, &previous, NULL)) {
        return 33;
    }
    puts("PASS: POSIX sigsuspend atomically waits and restores the previous mask.");
    return 0;
}
static bool check_rights(void)
{
    int receive = socket(AF_UNIX, SOCK_DGRAM, 0), send = socket(AF_UNIX, SOCK_DGRAM, 0);
    struct sockaddr_un address = {.sun_family = AF_UNIX, .sun_path = "/tmp/posix-rights"};
    int way[2];
    if (receive < 0 || send < 0 || bind(receive, (const struct sockaddr *)&address, sizeof(address)) ||
        connect(send, (const struct sockaddr *)&address, sizeof(address)) || pipe(way)) {
        return false;
    }
    int file = open("/boot/HELLO.ELF", O_RDONLY);
    if (file < 0) { return false; }
    _Alignas(struct cmsghdr) unsigned char buffer[CMSG_SPACE(2 * sizeof(int))] = {0};
    char byte = 'M';
    struct iovec iov = {.iov_base = &byte, .iov_len = 1};
    struct msghdr message = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = buffer, .msg_controllen = sizeof(buffer)};
    struct cmsghdr *cmsg = CMSG_FIRSTHDR(&message);
    *cmsg = (struct cmsghdr){CMSG_LEN(2 * sizeof(int)), SOL_SOCKET, SCM_RIGHTS};
    int original[2] = {way[0], file};
    memcpy(CMSG_DATA(cmsg), original, sizeof(original));
    if (sendmsg(send, &message, 0) != 1 || close(file) || close(way[0]) || write(way[1], "P", 1) != 1 ||
        close(way[1]) || close(send)) {
        return false;
    }
    byte = 0;
    if (recvmsg(receive, &message, MSG_CMSG_CLOEXEC) != 1 || byte != 'M' || message.msg_flags) { return false; }
    cmsg = CMSG_FIRSTHDR(&message);
    if (!cmsg || cmsg->cmsg_type != SCM_RIGHTS || cmsg->cmsg_len != CMSG_LEN(sizeof(original))) { return false; }
    int transferred[2];
    memcpy(transferred, CMSG_DATA(cmsg), sizeof(transferred));
    return read(transferred[0], &byte, 1) == 1 && byte == 'P' && read(transferred[0], &byte, 1) == 0 &&
        read(transferred[1], &byte, 1) == 1 && byte == 0x7f && !close(transferred[0]) && !close(transferred[1]) &&
        !close(receive);
}

static int portable_runtime(void)
{
    char original[256], cwd[1024], small[1] = {'!'};
    if (!getcwd(original, sizeof(original)) || chdir("/boot") || getcwd(cwd, sizeof(cwd)) != cwd ||
        strcmp(cwd, "/boot") || getcwd(small, sizeof(small)) || errno != ERANGE || small[0] != '!' || getcwd(cwd, 0) ||
        errno != EINVAL || !getcwd(cwd, 6) || chdir(original)) {
        return 50;
    }
    DIR *dir = opendir("/boot");
    if (!dir) { return 51; }
    struct dirent *entry = readdir(dir);
    if (!entry || !entry->d_name[0]) { return 51; }
    char first[256];
    (void)strlcpy(first, entry->d_name, sizeof(first));
    rewinddir(dir);
    entry = readdir(dir);
    if (!entry || strcmp(first, entry->d_name) || closedir(dir)) { return 51; }
    if (opendir("") != NULL || errno != ENOENT || dup3(-1, -1, 0) != -1 || errno != EBADF || dup2(-1, 0) != -1 ||
        errno != EBADF || close(-1) != -1 || errno != EBADF || lseek(-1, 0, SEEK_SET) != -1 || errno != EBADF ||
        fsync(-1) != -1 || errno != EBADF || listen(-1, 1) != -1 || errno != EBADF || bind(-1, NULL, 0) != -1 ||
        errno != EBADF || connect(-1, NULL, 0) != -1 || errno != EBADF) {
        return 52;
    }
    if (strcmp(strerror(ECANCELED), "Operation canceled") || strcmp(strerror(EDEADLK), "Resource deadlock") ||
        strcmp(strerror(EOWNERDEAD), "Owner died") || UOS_ESTOPPED == UOS_EDEADLK) {
        return 52;
    }
    int stat_fd = open("/boot/HELLO.ELF", O_RDONLY);
    struct uos_file_info finfo = {0};
    if (stat_fd < 0 || uos_nfd_fstat((unsigned)stat_fd, &finfo) || !finfo.bytes ||
        uos_nfd_fstat(UOS_NUMBERED_FD_MAX, &finfo) != UOS_EBADF || close(stat_fd)) {
        return 52;
    }
    if (chmod(NULL, 0) != -1 || errno != EFAULT || chown(NULL, 0, 0) != -1 || errno != EFAULT ||
        link(NULL, "/tmp/a") != -1 || errno != EFAULT || symlink("a", NULL) != -1 || errno != EFAULT ||
        readlink(NULL, cwd, sizeof(cwd)) != -1 || errno != EFAULT || unlink(NULL) != -1 || errno != EFAULT ||
        strcmp(strerror(EXDEV), "Cross-device operation") || strcmp(strerror(EISDIR), "Is a directory")) {
        return 52;
    }
    int fds[2];
    if (pipe2(fds, O_CREAT) != -1 || errno != EINVAL || pipe2(fds, O_CLOEXEC) || dup3(fds[0], fds[0], 0) != -1 ||
        errno != EINVAL || dup3(fds[0], 15, O_CLOEXEC) != 15 || write(fds[1], "A", 1) != 1 || read(15, cwd, 1) != 1 ||
        cwd[0] != 'A') {
        return 53;
    }
    char read_fd[16], write_fd[16];
    snprintf(read_fd, sizeof(read_fd), "%d", fds[0]);
    snprintf(write_fd, sizeof(write_fd), "%d", fds[1]);
    char *args[] = {"posixchk", "cloexec", read_fd, write_fd, NULL};
    pid_t child = -1;
    int status;
    errno = ERANGE;
    if (posix_spawn(&child, "/boot/POSIXCHK.ELF", NULL, NULL, args, NULL) || errno != ERANGE ||
        waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status) != 0 || close(fds[0]) ||
        close(fds[1]) || close(15)) {
        return 54;
    }
    child = -1;
    errno = ERANGE;
    if (posix_spawn(&child, "/boot/NOFILE.ELF", NULL, NULL, args, NULL) != ENOENT || child != -1 || errno != ERANGE) {
        return 55;
    }
    struct timespec resolution, before, after;
    if (clock_getres(CLOCK_MONOTONIC, &resolution) || resolution.tv_sec || resolution.tv_nsec != 1000000L ||
        clock_getres(CLOCK_REALTIME, &resolution) || resolution.tv_sec != 1 || resolution.tv_nsec ||
        clock_getres(-1, NULL) != -1 || errno != EINVAL || sleep(0) || clock_gettime(CLOCK_MONOTONIC, &before) ||
        usleep(20000) || clock_gettime(CLOCK_MONOTONIC, &after) ||
        (after.tv_sec - before.tv_sec) * 1000000000LL + after.tv_nsec - before.tv_nsec < 19000000LL) {
        return 56;
    }
    struct sigaction alarm = {.sa_handler = handler};
    sig_atomic_t previous = handled;
    int64_t timer = uos_timer_open();
    if (timer < 0 || sigaction(SIGALRM, &alarm, NULL) || uos_timer_notify((uint64_t)timer, true) ||
        uos_timer_arm((uint64_t)timer, 100, 0)) {
        return 58;
    }
    unsigned remaining = sleep(2);
    if (!remaining || remaining > 2 || errno != EINTR || handled != previous + 1 || uos_timer_close((uint64_t)timer)) {
        return 58;
    }
    puts("PASS: POSIX cwd, directory streams, path errors, CLOEXEC, spawn and timing.");
    return 0;
}

/* POSIXCHK signals (task 548): SIGSEGV with the fault address and a retried
 * store, SA_RESTART on an interrupted futex wait, SIGCHLD on child exit, and
 * stop and continue of a child. */
static volatile uintptr_t segv_address;
static volatile sig_atomic_t segv_count, alarm_count, child_count;
static void *segv_page;

static void segv_handler(int signal, uintptr_t address)
{
    if (signal != SIGSEGV) { return; }
    segv_address = address;
    ++segv_count;
    (void)mprotect(segv_page, 4096, PROT_READ | PROT_WRITE);
}
static void alarm_handler(int signal)
{
    if (signal == SIGALRM) { ++alarm_count; }
}
static void child_handler(int signal)
{
    if (signal == SIGCHLD) { ++child_count; }
}

static volatile uint32_t restart_word;
static void *restart_waker(void *argument)
{
    (void)argument;
    (void)usleep(200000);
    __atomic_store_n(&restart_word, 1, __ATOMIC_RELEASE);
    (void)uos_word_wake(&restart_word, 1);
    return NULL;
}

/* One futex wait interrupted by SIGALRM after 50 ms; the word changes at
 * 200 ms. Returns the wait's result and its duration. */
static int64_t interrupted_wait(int flags, int64_t *elapsed_us)
{
    struct sigaction alarm = {.sa_handler = alarm_handler, .sa_flags = flags};
    pthread_t waker;
    int64_t timer = uos_timer_open();
    restart_word = 0;
    if (timer < 0 || sigaction(SIGALRM, &alarm, NULL) || uos_timer_notify((uint64_t)timer, true) ||
        pthread_create(&waker, NULL, restart_waker, NULL) || uos_timer_arm((uint64_t)timer, 50, 0)) {
        return INT64_MIN;
    }
    int64_t start = uos_time_us(), result = uos_word_wait(&restart_word, 0, 2000);
    *elapsed_us = uos_time_us() - start;
    if (pthread_join(waker, NULL) || uos_timer_close((uint64_t)timer)) { return INT64_MIN; }
    return result;
}

static int signal_checks(void)
{
    segv_page = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    struct sigaction segv = {.sa_handler = (void (*)(int))(uintptr_t)segv_handler};
    if (segv_page == MAP_FAILED || mprotect(segv_page, 4096, PROT_READ) || sigaction(SIGSEGV, &segv, NULL)) {
        return 70;
    }
    volatile unsigned char *target = (unsigned char *)segv_page + 123;
    *target = 0x5a;
    if (segv_count != 1 || segv_address != (uintptr_t)target || *target != 0x5a) { return 71; }

    int64_t waited = 0, plain = interrupted_wait(0, &waited);
    if (plain != UOS_EINTR || alarm_count != 1 || waited >= 150000) { return 72; }
    int64_t restarted = interrupted_wait(SA_RESTART, &waited);
    if (restarted != 0 || alarm_count != 2 || waited < 150000) { return 73; }

    struct sigaction chld = {.sa_handler = child_handler};
    if (sigaction(SIGCHLD, &chld, NULL)) { return 74; }
    pid_t child = fork();
    if (child < 0) { return 75; }
    if (!child) { _exit(7); }
    for (unsigned i = 0; i < 100 && !child_count; ++i) { (void)usleep(10000); }
    int status = 0;
    if (child_count != 1 || waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status) != 7) {
        return 76;
    }

    pid_t spinner = fork();
    if (spinner < 0) { return 77; }
    if (!spinner) {
        for (;;) { __asm__ volatile("" ::: "memory"); }
    }
    struct uos_sched_info before, during, after;
    (void)usleep(50000);
    if (kill(spinner, SIGTSTP) || uos_sched_get((uint64_t)spinner, &before)) { return 78; }
    (void)usleep(200000);
    if (uos_sched_get((uint64_t)spinner, &during) || during.user_ticks - before.user_ticks > 1) { return 79; }
    if (kill(spinner, SIGCONT)) { return 80; }
    (void)usleep(200000);
    if (uos_sched_get((uint64_t)spinner, &after) || after.user_ticks - during.user_ticks < 5) { return 81; }
    if (kill(spinner, SIGTERM) || waitpid(spinner, &status, 0) != spinner) { return 82; }
    printf(
        "PASS: POSIX signals: SIGSEGV address and retried store, EINTR without and restart with SA_RESTART, SIGCHLD, "
        "stop and continue (restarted wait %lld us).\n",
        (long long)waited);
    return 0;
}

/* POSIXCHK events (task 550): one event set watches eight timers (level),
 * a pipe (edge), a child's exit (one-shot) and a pending signal (level);
 * then the pipe switches to level and a regular file joins. */
static int64_t eset(unsigned op, uint64_t id, uint64_t address, uint64_t capacity, uint64_t ms)
{ return uos_call(UOS_SYS_EVENT_WAIT, op, id, address, UOS_EVENT_SET, capacity, ms); }
static int64_t eset_ctl(int64_t set, uint32_t op, uint32_t flags, uint64_t cookie, uint32_t source, uint64_t object)
{
    struct uos_event_set_ctl ctl = {op, flags, cookie, {.object = object, .source = source, .events = UOS_EVENT_READ}};
    return eset(UOS_ESET_CTL, (uint64_t)set, (uintptr_t)&ctl, 0, 0);
}

static int event_checks(void)
{
    enum { TIMERS = 8 };
    int64_t set = eset(UOS_ESET_CREATE, 0, 0, 0, 0), timers[TIMERS];
    if (set <= 0) { return 110; }
    for (unsigned i = 0; i < TIMERS; ++i) {
        timers[i] = uos_timer_open();
        if (timers[i] < 0 || uos_timer_arm((uint64_t)timers[i], 20 + 20 * i, 0) ||
            eset_ctl(set, UOS_ESET_ADD, 0, 100 + i, UOS_EVENT_TIMER, (uint64_t)timers[i])) {
            return 111;
        }
    }
    int fds[2];
    if (pipe(fds) || eset_ctl(set, UOS_ESET_ADD, UOS_ESET_EDGE, 200, UOS_EVENT_FD, (uint64_t)fds[0]) ||
        eset_ctl(set, UOS_ESET_ADD, 0, 200, UOS_EVENT_FD, (uint64_t)fds[0]) != UOS_EEXIST) {
        return 112;
    }
    pid_t child = fork();
    if (child < 0) { return 113; }
    if (!child) {
        (void)usleep(60000);
        _exit(write(fds[1], "x", 1) == 1 ? 0 : 1);
    }
    if (eset_ctl(set, UOS_ESET_ADD, UOS_ESET_ONESHOT, 400, UOS_EVENT_CHILD, (uint64_t)child) ||
        eset_ctl(set, UOS_ESET_ADD, 0, 500, UOS_EVENT_SIGNAL, 0)) {
        return 114;
    }
    unsigned fired = 0, order_ok = 1, pipe_edges = 0, exits = 0, signals = 0;
    struct uos_event_ready out[16];
    int64_t until = uos_time_us() + 3000000;
    while ((fired < TIMERS || !exits || !pipe_edges || !signals) && uos_time_us() < until) {
        int64_t n = eset(UOS_ESET_WAIT, (uint64_t)set, (uintptr_t)out, 16, 500);
        if (n < 0) { return 115; }
        for (int64_t i = 0; i < n; ++i) {
            uint64_t cookie = out[i].cookie;
            if (cookie >= 100 && cookie < 100 + TIMERS) {
                order_ok &= cookie == 100 + fired;
                ++fired;
                if (fired == 1 && kill(getpid(), SIGUSR1)) { return 116; }
                if (eset_ctl(set, UOS_ESET_DEL, 0, 0, UOS_EVENT_TIMER, (uint64_t)timers[cookie - 100])) { return 117; }
            } else if (cookie == 200) {
                ++pipe_edges;
            } else if (cookie == 400) {
                ++exits;
            } else if (cookie == 500) {
                ++signals;
                if (uos_signal_wait(10) != SIGUSR1 || eset_ctl(set, UOS_ESET_DEL, 0, 0, UOS_EVENT_SIGNAL, 0)) {
                    return 118;
                }
            }
        }
    }
    if (fired != TIMERS || !order_ok || pipe_edges != 1 || exits != 1 || signals != 1) {
        printf(
            "FAIL: events timers=%u order=%u pipe_edges=%u exits=%u signals=%u\n", fired, order_ok, pipe_edges, exits,
            signals);
        return 119;
    }
    /* The byte is still unread: edge stays quiet, level reports every time. */
    if (eset(UOS_ESET_WAIT, (uint64_t)set, (uintptr_t)out, 16, 50) != 0) { return 120; }
    if (eset_ctl(set, UOS_ESET_MOD, 0, 201, UOS_EVENT_FD, (uint64_t)fds[0])) { return 121; }
    for (unsigned round = 0; round < 2; ++round) {
        if (eset(UOS_ESET_WAIT, (uint64_t)set, (uintptr_t)out, 16, 0) != 1 || out[0].cookie != 201) { return 122; }
    }
    int file = open("/boot/SPIN.ELF", O_RDONLY);
    if (file < 0 || eset_ctl(set, UOS_ESET_ADD, 0, 300, UOS_EVENT_FD, (uint64_t)file) ||
        eset(UOS_ESET_WAIT, (uint64_t)set, (uintptr_t)out, 16, 0) != 2) {
        return 123;
    }
    int status;
    if (waitpid(child, &status, 0) != child || eset(UOS_ESET_CLOSE, (uint64_t)set, 0, 0, 0) ||
        eset(UOS_ESET_WAIT, (uint64_t)set, (uintptr_t)out, 16, 0) != UOS_EBADF) {
        return 124;
    }
    printf(
        "PASS: event set: %u timers in order, pipe edge once, child exit one-shot, signal, level pipe and file.\n",
        fired);
    return 0;
}

/* POSIXCHK limits (task 551): each limit returns its documented error, a
 * child cannot raise a limit after dropping root, and CPU time matches a
 * calibrated busy loop. */
static int64_t native_limit(uint32_t resource, uint64_t value)
{
    struct uos_rlimit request = {.resource = resource, .value = value};
    return uos_call4(UOS_SYS_CGROUP, UOS_CGROUP_RLIMIT_SET, (uintptr_t)&request, sizeof(request), 0);
}
static int recurse(unsigned depth)
{
    volatile char frame[1024];
    frame[0] = (char)depth;
    return depth ? recurse(depth - 1) + frame[0] : frame[0];
}

static int limit_checks(void)
{
    struct rlimit limit;
    if (getrlimit(RLIMIT_NOFILE, &limit) || limit.rlim_cur != RLIM_INFINITY) { return 130; }
    /* NOFILE: ENOSPC once the open descriptors reach the limit. */
    limit = (struct rlimit){8, 8};
    if (setrlimit(RLIMIT_NOFILE, &limit) || getrlimit(RLIMIT_NOFILE, &limit) || limit.rlim_cur != 8) { return 131; }
    int fds[16];
    unsigned opened = 0;
    for (; opened < 16; ++opened) {
        fds[opened] = open("/boot/SPIN.ELF", O_RDONLY);
        if (fds[opened] < 0) { break; }
    }
    if (!opened || opened > 8 || errno != ENOSPC) { return 132; }
    for (unsigned i = 0; i < opened; ++i) { (void)close(fds[i]); }
    limit = (struct rlimit){RLIM_INFINITY, RLIM_INFINITY};
    if (setrlimit(RLIMIT_NOFILE, &limit)) { return 133; }
    /* AS: ENOMEM for a mapping past the limit. */
    if (native_limit(UOS_RLIMIT_AS, 8u << 20)) { return 134; }
    void *small = mmap(NULL, 1u << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    void *large = mmap(NULL, 16u << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (small == MAP_FAILED || large != MAP_FAILED || errno != ENOMEM || munmap(small, 1u << 20) ||
        native_limit(UOS_RLIMIT_AS, 0)) {
        return 135;
    }
    /* NPROC: EAGAIN for a second live child. */
    limit = (struct rlimit){1, 1};
    if (setrlimit(RLIMIT_NPROC, &limit)) { return 136; }
    pid_t first = fork();
    if (first < 0) { return 137; }
    if (!first) {
        (void)usleep(200000);
        _exit(0);
    }
    pid_t second = fork();
    if (second == 0) { _exit(9); }
    int status;
    if (second != -1 || errno != EAGAIN || waitpid(first, &status, 0) != first) { return 138; }
    limit = (struct rlimit){RLIM_INFINITY, RLIM_INFINITY};
    if (setrlimit(RLIMIT_NPROC, &limit)) { return 139; }
    /* STACK and CPU in children: a deep recursion faults, a spin is stopped. */
    /* The same 48 KiB recursion must finish without a limit and fault under a 32 KiB one. */
    for (unsigned limited = 0; limited < 2; ++limited) {
        pid_t deep = fork();
        if (!deep) {
            limit = (struct rlimit){32 * 1024, 32 * 1024};
            if (limited && setrlimit(RLIMIT_STACK, &limit)) { _exit(1); }
            _exit(recurse(48) == 12345 ? 2 : 3);
        }
        if (deep < 0 || waitpid(deep, &status, 0) != deep) { return 140; }
        bool faulted = !WIFEXITED(status);
        if (limited ? !faulted : (faulted || WEXITSTATUS(status) != 3)) {
            printf("FAIL: stack limited=%u status=%d\n", limited, status);
            return 140;
        }
    }
    pid_t spin = fork();
    if (!spin) {
        if (native_limit(UOS_RLIMIT_CPU, 300000)) { _exit(1); }
        for (;;) { __asm__ volatile("" ::: "memory"); }
    }
    int64_t started = uos_time_us();
    if (spin < 0 || waitpid(spin, &status, 0) != spin || (status >> 8 & 255) != UOS_CPU_LIMIT_CODE ||
        uos_time_us() - started > 2000000) {
        return 141;
    }
    /* A dropped root cannot raise a limit; lowering still works. */
    pid_t dropped = fork();
    if (!dropped) {
        limit = (struct rlimit){32, 32};
        if (setrlimit(RLIMIT_NOFILE, &limit) || setresuid(1000, 1000, 1000)) { _exit(1); }
        limit = (struct rlimit){64, 64};
        bool refused = setrlimit(RLIMIT_NOFILE, &limit) == -1 && errno == EACCES;
        limit = (struct rlimit){16, 16};
        _exit(refused && !setrlimit(RLIMIT_NOFILE, &limit) ? 0 : 2);
    }
    if (dropped < 0 || waitpid(dropped, &status, 0) != dropped || !WIFEXITED(status) || WEXITSTATUS(status)) {
        return 142;
    }
    /* CPU time of a calibrated one-second busy loop, within 2 %. */
    struct uos_cpu_times before, after;
    if (uos_call4(UOS_SYS_CGROUP, UOS_CGROUP_TIMES, (uintptr_t)&before, sizeof(before), 0)) { return 143; }
    int64_t start = uos_time_us(), wall;
    while ((wall = uos_time_us() - start) < 1000000) { __asm__ volatile("" ::: "memory"); }
    if (uos_call4(UOS_SYS_CGROUP, UOS_CGROUP_TIMES, (uintptr_t)&after, sizeof(after), 0)) { return 144; }
    uint64_t cpu = after.user_us + after.system_us - before.user_us - before.system_us;
    uint64_t error = cpu > (uint64_t)wall ? cpu - (uint64_t)wall : (uint64_t)wall - cpu;
    bool close_enough = error * 50 <= (uint64_t)wall;
    printf(
        "%s: limits: NOFILE at %u descriptors, AS, NPROC, STACK fault, CPU stop, no raise after drop; busy loop "
        "wall=%lld us cpu=%llu us system=%llu us.\n",
        close_enough ? "PASS" : "FAIL", opened, (long long)wall, (unsigned long long)cpu,
        (unsigned long long)(after.system_us - before.system_us));
    return close_enough ? 0 : 145;
}

/* POSIXCHK creds (task 549): a permission matrix for owner, group and other
 * with read, write and execute, a supplementary group, a temporary drop to
 * an unprivileged effective ID that the saved ID can undo, and a full drop
 * that cannot be undone. Run as root. */
static bool may_open(const char *path, int flags)
{
    int fd = open(path, flags);
    if (fd >= 0) { (void)close(fd); }
    return fd >= 0;
}
/* Exec checks the execute bit for the caller's class; spawn does not, so
 * programs written by earlier releases without execute bits still launch.
 * A forked child tries the exec: EACCES means refused, any other failure
 * (the file is no ELF) means the permission check passed. */
static bool may_exec(const char *path)
{
    pid_t child = fork();
    if (child < 0) { return false; }
    if (!child) {
        char *argv[] = {(char *)path, NULL}, *envp[] = {NULL};
        (void)execve(path, argv, envp);
        _exit(errno == EACCES ? 77 : 78);
    }
    int status = 0;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status)) { return false; }
    return WEXITSTATUS(status) != 77;
}

static int credential_checks(void)
{
    static const struct {
        const char *name;
        uid_t uid;
        gid_t gid;
        unsigned shift;
    } classes[3] = {{"owner", 1000, 2000, 6}, {"group", 1001, 2000, 3}, {"other", 1001, 2001, 0}};
    static const char bits[3] = {'r', 'w', 'x'};
    char path[48];
    uid_t r, e, s;
    if (getresuid(&r, &e, &s) || r || e || s) { return 90; }
    int64_t made = uos_mkdir("/permtest");
    if ((made && made != UOS_EEXIST) || uos_vfs_control(UOS_VFS_CHMOD, "/permtest", 0777, 0)) { return 91; }
    for (unsigned c = 0; c < 3; ++c) {
        for (unsigned b = 0; b < 3; ++b) {
            snprintf(path, sizeof(path), "/permtest/%s-%c", classes[c].name, bits[b]);
            int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
            if (fd < 0 || write(fd, "x", 1) != 1 || close(fd) || chmod(path, (4u >> b) << classes[c].shift) ||
                chown(path, classes[c].uid, classes[c].gid)) {
                return 92;
            }
        }
    }
    int fd = open("/permtest/supplementary", O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0 || close(fd) || chmod("/permtest/supplementary", 0040) || chown("/permtest/supplementary", 1001, 3000)) {
        return 93;
    }
    const gid_t extra[1] = {3000};
    if (setgroups(1, extra) || setresgid(UOS_ID_KEEP, 2000, UOS_ID_KEEP) || setresuid(UOS_ID_KEEP, 1000, UOS_ID_KEEP) ||
        geteuid() != 1000 || getuid() != 0 || getegid() != 2000) {
        return 94;
    }
    unsigned checked = 0;
    for (unsigned c = 0; c < 3; ++c) {
        for (unsigned b = 0; b < 3; ++b) {
            snprintf(path, sizeof(path), "/permtest/%s-%c", classes[c].name, bits[b]);
            bool read_ok = may_open(path, O_RDONLY), write_ok = may_open(path, O_WRONLY), exec_ok = may_exec(path);
            if (read_ok != (b == 0) || write_ok != (b == 1) || exec_ok != (b == 2)) {
                printf("FAIL: permission %s r=%d w=%d x=%d\n", path, read_ok, write_ok, exec_ok);
                return 95;
            }
            checked += 3;
        }
    }
    if (!may_open("/permtest/supplementary", O_RDONLY) || may_open("/permtest/supplementary", O_WRONLY)) { return 96; }
    if (setresuid(UOS_ID_KEEP, 0, UOS_ID_KEEP) || geteuid() || setresgid(UOS_ID_KEEP, 0, UOS_ID_KEEP) ||
        setgroups(0, NULL)) {
        return 97;
    }
    /* Root again; OurOS checks root against the owner bits, without a bypass. */
    if (!may_open("/permtest/owner-r", O_RDONLY)) { return 98; }
    if (setresgid(2000, 2000, 2000) || setresuid(1000, 1000, 1000)) { return 99; }
    gid_t root_group[1] = {0};
    if (setresuid(UOS_ID_KEEP, 0, UOS_ID_KEEP) != -1 || setuid(0) != -1 || setgroups(1, root_group) != -1 ||
        getresuid(&r, &e, &s) || r != 1000 || e != 1000 || s != 1000 || may_open("/permtest/owner-w", O_RDONLY)) {
        return 100;
    }
    printf(
        "PASS: credentials: %u permission checks across owner, group and other; supplementary group; temporary "
        "drop undone through the saved ID; full drop final.\n",
        checked);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 4 && !strcmp(argv[1], "cloexec")) {
        if (close(atoi(argv[2])) != -1 || errno != EBADF || close(atoi(argv[3])) != -1 || errno != EBADF ||
            close(15) != -1 || errno != EBADF) {
            return 57;
        }
        return 0;
    }
    if (argc == 2) {
        if (!strcmp(argv[1], "threads")) { return thread_libc(); }
        if (!strcmp(argv[1], "signals")) { return signal_checks(); }
        if (!strcmp(argv[1], "creds")) { return credential_checks(); }
        if (!strcmp(argv[1], "events")) { return event_checks(); }
        if (!strcmp(argv[1], "limits")) { return limit_checks(); }
        if (!strcmp(argv[1], "tty")) { return tty_checks(); }
        if (!strcmp(argv[1], "suspend")) { return suspend_checks(); }
        if (!strcmp(argv[1], "owner")) { return extent_owner(true); }
        if (!strcmp(argv[1], "peer")) { return extent_owner(false); }
        struct sigaction action;
        char byte;
        int fd = atoi(argv[1]);
        if (strcmp(argv[0], "replacement") || !getenv("INHERITED") || strcmp(getenv("INHERITED"), "yes") ||
            sigaction(SIGUSR1, NULL, &action) || action.sa_handler != SIG_DFL || read(fd, &byte, 1) != 1 ||
            byte != 'B' || read(fd, &byte, 1) != 0 || close(fd)) {
            return 31;
        }
        return 7;
    }
    cpu_set_t cpus;
    if (sched_getaffinity(0, sizeof(cpus), &cpus) || !CPU_ISSET(0, &cpus)) { return 10; }
    CPU_ZERO(&cpus);
    CPU_SET(0, &cpus);
    if (sched_setaffinity(0, sizeof(cpus), &cpus) || sched_getaffinity(0, sizeof(cpus), &cpus) || cpus.bits != 1) {
        return 11;
    }
    struct sigaction action = {.sa_handler = handler};
    if (sigaction(SIGUSR1, &action, NULL) || raise(SIGUSR1) || handled != 1 || raise(SIGUSR1) || handled != 2) {
        return 2;
    }
    if (!check_rights()) { return 9; }
    struct stat info;
    int file = open("/boot/HELLO.ELF", O_RDONLY), descriptors[2];
    char byte;
    struct flock record = {.l_type = F_RDLCK, .l_whence = SEEK_SET, .l_len = 8};
    if (file < 0 || stat("/boot/HELLO.ELF", &info) || !S_ISREG(info.st_mode) || read(file, &byte, 1) != 1 ||
        byte != 0x7f || flock(file, LOCK_SH | LOCK_NB) || fcntl(file, F_SETLK, &record) || flock(file, LOCK_UN) ||
        close(file) || pipe(descriptors)) {
        return 3;
    }
    pid_t child = fork();
    if (child < 0) { return 4; }
    if (!child) {
        if (close(descriptors[1]) || read(descriptors[0], &byte, 1) != 1 || byte != 'A' || raise(SIGUSR1) ||
            handled != 3) {
            _exit(5);
        }
        char fd[16];
        snprintf(fd, sizeof(fd), "%d", descriptors[0]);
        char *args[] = {"replacement", fd, NULL}, *env[] = {"INHERITED=yes", NULL};
        execve("/boot/POSIXCHK.ELF", args, env);
        _exit(6);
    }
    int status;
    if (close(descriptors[0]) || waitpid(child, &status, WNOHANG) != 0 || write(descriptors[1], "AB", 2) != 2 ||
        close(descriptors[1]) || waitpid(-1, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status) != 7 ||
        waitpid(child, &status, 0) != -1 || errno != ECHILD) {
        return 8;
    }
    puts("PASS: POSIX signal return, descriptor I/O, pipe, fork, execve and waitpid.");
    puts("PASS: POSIX SCM_RIGHTS carries a pipe and a file in one message.");
    puts("PASS: POSIX flock and fcntl advisory locking.");
    int checked = poll_checks();
    return checked ? checked : portable_runtime();
}
