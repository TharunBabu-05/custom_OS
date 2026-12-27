/* jobchk: sessions, process groups and the controlling terminal (task 574).
 * Run from the shell, which gives each job its own group and the terminal.
 * The cases check getpgid, getsid, setpgid, setsid, tcgetpgrp/tcsetpgrp
 * and job info, and SIGTTIN for a child that reads from the background:
 * handled (EINTR), ignored (EIO) and by default, which stops the child
 * until its group gets the terminal and SIGCONT, and then reads again.
 * `jobchk read` reads one line and prints it, for the shell-level test. */
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "user.h"

static unsigned cases, failures;
static void check(bool good, const char *what)
{
    ++cases;
    if (!good) { ++failures; }
    printf("%s %02u %s\n", good ? "ok" : "FAIL", cases, what);
}
static int reap(pid_t child)
{
    int status = -1;
    return waitpid(child, &status, 0) == child ? status : -1;
}
static int64_t ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static volatile int ttin_hits;
static void on_ttin(int signal) { ttin_hits += signal == SIGTTIN; }

static int background_read(int how)
{
    if (setpgid(0, 0)) { return 10; }
    char line[32];
    if (how == 1) {
        struct sigaction action = {.sa_handler = on_ttin};
        if (sigaction(SIGTTIN, &action, NULL)) { return 11; }
        int64_t got = uos_readline(line, sizeof(line));
        return got == UOS_EINTR && ttin_hits == 1 ? 0 : 12;
    }
    if (how == 2) {
        struct sigaction ignore = {.sa_handler = SIG_IGN};
        if (sigaction(SIGTTIN, &ignore, NULL)) { return 13; }
        return uos_readline(line, sizeof(line)) == UOS_EIO ? 0 : 14;
    }
    /* Default: stop here; after the parent hands over the terminal, the
     * same read runs again in the foreground, and times out. */
    return uos_readkey(300) == UOS_ETIMEDOUT ? 0 : 15;
}

static bool stopped(pid_t child)
{
    struct uos_child_info info;
    for (int64_t start = ms(); ms() - start < 3000; usleep(10000)) {
        if (!uos_child_poll((uint64_t)child, &info) && info.state == UOS_PROCESS_STOPPED) { return true; }
    }
    return false;
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "read")) {
        char line[64];
        int64_t got;
        do {
            got = uos_readline(line, sizeof(line));
        } while (got == UOS_EINTR);
        if (got < 0) { return 3; }
        printf("jobchk read: %s\n", line);
        return 0;
    }
    pid_t self = getpid(), group = getpgrp(), session = getsid(0);
    check(group == self && session > 0 && session != self, "the shell made this job a group leader in its session");
    check(tcgetpgrp(0) == group, "the job's group owns the terminal");
    errno = 0;
    check(setsid() < 0 && errno == EPERM, "a group leader cannot start a session");
    errno = 0;
    check(tcsetpgrp(0, 999999) < 0 && errno == EPERM, "the terminal refuses a group that does not exist");
    errno = 0;
    check(setpgid(session, 0) < 0 && errno == ESRCH, "setpgid refuses the shell, which is not a child");

    pid_t child = fork();
    if (!child) {
        usleep(400000);
        _exit(0);
    }
    bool joined = getpgid(child) == group && getsid(child) == session;
    check(joined && !setpgid(child, 0) && getpgid(child) == child, "a child moves to a group of its own");
    check(!setpgid(child, group) && getpgid(child) == group, "and back into the parent's group");
    (void)reap(child);

    child = fork();
    if (!child) {
        pid_t sid = setsid();
        char line[8];
        errno = 0;
        bool alone = sid == getpid() && getsid(0) == sid && getpgrp() == sid && tcgetpgrp(0) < 0 && errno == ENOTTY;
        bool refused = uos_readline(line, sizeof(line)) == UOS_ENOTTY;
        errno = 0;
        bool apart = setpgid(0, group) < 0 && errno == EPERM;
        _exit(alone && refused && apart ? 0 : 1);
    }
    int status = reap(child);
    check(
        WIFEXITED(status) && !WEXITSTATUS(status),
        "a new session has no controlling terminal and cannot join an old group");

    struct uos_job_info info;
    struct uos_rlimit nofile = {.resource = UOS_RLIMIT_NOFILE};
    for (volatile uint64_t spin = 0, start = (uint64_t)ms(); (uint64_t)ms() - start < 300; ++spin) {}
    bool known = !uos_job_info(0, &info) &&
        !uos_call4(UOS_SYS_CGROUP, UOS_CGROUP_RLIMIT_GET, (uintptr_t)&nofile, sizeof(nofile), 0);
    check(
        known && info.pid == (uint64_t)self && info.pgid == (uint64_t)group && info.sid == (uint64_t)session &&
            info.foreground == (uint64_t)group &&
            info.flags == (UOS_JOB_TERMINAL | UOS_JOB_FOREGROUND | UOS_JOB_GROUP_LEADER) &&
            info.limits[UOS_RLIMIT_NOFILE] == nofile.value && info.user_us >= 150000,
        "job info reports the group, session, terminal, limits and CPU time");
    printf(
        "jobchk info pid=%llu pgid=%llu sid=%llu user_us=%llu system_us=%llu\n", (unsigned long long)info.pid,
        (unsigned long long)info.pgid, (unsigned long long)info.sid, (unsigned long long)info.user_us,
        (unsigned long long)info.system_us);

    child = fork();
    if (!child) { _exit(background_read(1)); }
    status = reap(child);
    check(WIFEXITED(status) && !WEXITSTATUS(status), "a background read with a SIGTTIN handler returns EINTR");
    child = fork();
    if (!child) { _exit(background_read(2)); }
    status = reap(child);
    check(WIFEXITED(status) && !WEXITSTATUS(status), "a background read with SIGTTIN ignored fails with EIO");
    child = fork();
    if (!child) { _exit(background_read(3)); }
    bool halted = stopped(child);
    check(halted, "a background read stops the child's group with SIGTTIN");
    bool handed = !tcsetpgrp(0, child) && !kill(child, SIGCONT);
    status = reap(child);
    (void)tcsetpgrp(0, group);
    check(
        handed && WIFEXITED(status) && !WEXITSTATUS(status),
        "given the terminal and SIGCONT, it reads again in the foreground");
    check(tcgetpgrp(0) == group, "the terminal returns to this job");
    printf(
        failures ? "FAIL: jobchk %u of %u cases failed.\n" : "PASS: jobchk %u job control cases.\n",
        failures ? failures : cases, cases);
    return failures != 0;
}
