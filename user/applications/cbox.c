/* cbox: the program inside the task 611 test image. It reports what a
 * container sees: its PID, the image's /etc/motd, that its own writes stay
 * its own while another container runs, that nothing outside its root is
 * visible, that its pledge refuses networking, and its resource group's
 * page limit. `cbox hog KIB` touches that much memory, which a small
 * limit stops. */
#include "libc.h"
#include "user.h"

static void read_line(const char *path, char *out, size_t capacity)
{
    out[0] = 0;
    int64_t h = uos_open(path, UOS_READ);
    if (h < 0) { return; }
    int64_t n = uos_read((uint64_t)h, out, capacity - 1);
    (void)uos_close((uint64_t)h);
    out[n > 0 ? n : 0] = 0;
    char *newline = strchr(out, '\n');
    if (newline) { *newline = 0; }
}

int app_main(void)
{
    char name[40] = "?", motd[64], back[40], mode[8] = "", amount[16] = "";
    (void)uos_getenv("CONTAINER", name, sizeof(name));
    if (uos_argc() >= 3 && uos_arg(1, mode, sizeof(mode)) > 0 && !strcmp(mode, "hog") &&
        uos_arg(2, amount, sizeof(amount)) > 0) {
        unsigned kib = 0;
        sscanf(amount, "%u", &kib);
        int64_t at = uos_mmap(NULL, (size_t)kib * 1024, UOS_READ | UOS_WRITE, UOS_MAP_PRIVATE | UOS_MAP_ANON, 0, 0);
        if (at <= 0) { return 3; }
        for (unsigned i = 0; i < kib / 4; ++i) { ((volatile unsigned char *)(uintptr_t)at)[i * 4096] = 1; }
        printf("box %s hog=%u KiB ok\n", name, kib);
        return 0;
    }
    read_line("/etc/motd", motd, sizeof(motd));
    if (uos_replace("/owner.txt", name, strlen(name)) < 0) { return 4; }
    (void)uos_sleep_ms(1500); /* the other container writes its own /owner.txt meanwhile */
    read_line("/owner.txt", back, sizeof(back));
    struct uos_entry entry;
    bool sealed = uos_stat("/data", &entry) && uos_stat("/images", &entry) && uos_stat("/containers", &entry);
    struct uos_udp_peer peer = {.ipv4 = {10, 0, 2, 2}, .port = 53};
    int64_t udp = uos_udp_open(&peer);
    struct uos_cgroup_info info = {0};
    int64_t got = uos_call4(UOS_SYS_CGROUP, UOS_CGROUP_INFO, (uintptr_t)&info, sizeof(info), 0);
    printf(
        "box %s pid=%lld motd=%s owner=%s sealed=%s inet=%s limit=%u\n", name, (long long)uos_getpid(), motd,
        !strcmp(back, name) ? "ok" : "bad", sealed ? "ok" : "bad", udp == UOS_EACCES ? "refused" : "allowed",
        got ? 0u : info.limits.pages);
    return 0;
}
