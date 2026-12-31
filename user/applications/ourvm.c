#include "ourhv_abi.h"
#include "native_object.h"

enum { DATA = 0x10000, STACK = 0x17ff0, COW_WORD = 0x16000 };
static unsigned controller;
static unsigned page_limit, cpu_limit, device_limit;
static bool group_console;

static int64_t invoke(struct uos_hv_call *io)
{ return uos_call(UOS_SYS_NUMBERED_FD, UOS_NFD_IOCTL, controller, UOS_IOCTL_HV, (uintptr_t)io, sizeof(*io), 0); }

static int64_t simple(unsigned op, uint64_t vm, uint64_t a, uint64_t b, uint64_t c)
{
    struct uos_hv_call io = {.op = op, .handle = vm, .a = a, .b = b, .c = c};
    return invoke(&io);
}
static bool path_call(unsigned op, uint64_t vm, const char *path, uint64_t *result)
{
    struct uos_hv_call io = {.op = op, .handle = vm};
    size_t n = strlen(path);
    if (n >= sizeof(io.data.raw)) { return false; }
    memcpy(io.data.raw, path, n + 1);
    int64_t error = invoke(&io);
    if (error) {
        printf(
            "ourvm: %s failed (%lld)\n",
            (op == HV_LOAD || op == HV_LOAD_PORTABLE) ? "restore"
                : op == HV_SAVE                       ? "save"
                                                      : "disk attach",
            (long long)error);
        return false;
    }
    if (result) { *result = io.handle; }
    return true;
}
static uint64_t new_guest(void)
{
    struct uos_hv_call io = {.op = HV_CREATE, .a = page_limit, .b = cpu_limit, .c = device_limit};
    return invoke(&io) ? 0 : io.handle;
}
static bool attach_overlay(uint64_t vm, const char *base, const char *overlay)
{
    struct uos_hv_call io = {.op = HV_DISK_OVERLAY, .handle = vm, .a = strlen(base) + 1};
    size_t length = strlen(overlay) + 1;
    if (io.a + length > sizeof(io.data.raw)) { return false; }
    memcpy(io.data.raw, base, io.a);
    memcpy(io.data.raw + io.a, overlay, length);
    return !invoke(&io);
}

static void print_digest(const unsigned char hash[32])
{
    for (unsigned i = 0; i < 32; ++i) { printf("%02x", (unsigned)hash[i]); }
    uos_puts("\n");
}

static bool checkpoint_info(const char *path)
{
    struct uos_hv_call io = {.op = HV_CHECKPOINT_INFO};
    if (strlen(path) >= sizeof(io.data.raw)) { return false; }
    memcpy(io.data.raw, path, strlen(path) + 1);
    if (invoke(&io)) {
        uos_puts("ourvm: incompatible checkpoint or backing disk\n");
        return false;
    }
    struct uos_hv_inventory info;
    memcpy(&info, io.data.raw, sizeof(info));
    printf(
        "checkpoint v%llu pages=%llu/%llu vcpus=%llu devices=0x%llx limit=%llu disk=%llu bytes\n",
        (unsigned long long)info.version, (unsigned long long)info.pages, (unsigned long long)info.page_limit,
        (unsigned long long)info.vcpus, (unsigned long long)info.devices, (unsigned long long)info.device_limit,
        (unsigned long long)info.disk_bytes);
    uos_puts("disk sha256=");
    print_digest(info.disk_sha256);
    uos_puts("base sha256=");
    print_digest(info.base_sha256);
    return true;
}
static bool transfer(unsigned op, uint64_t vm, uint64_t ipa, void *data, size_t bytes)
{
    if (bytes > UOS_HV_TRANSFER) { return false; }
    struct uos_hv_call io = {.op = op, .handle = vm, .a = ipa, .b = bytes};
    if (op == HV_WRITE || op == HV_CONSOLE_IN) { memcpy(io.data.raw, data, bytes); }
    if (invoke(&io)) { return false; }
    if (op == HV_CONSOLE_IN && io.b != bytes) { return false; }
    if (op == HV_READ) { memcpy(data, io.data.raw, bytes); }
    return true;
}

static bool launch(uint64_t vm, const char *image, unsigned mode)
{
    int64_t file = uos_open(image, UOS_READ);
    if (file < 0) { return false; }
    struct uos_file_info info;
    bool ok = uos_fstat(file, &info) == 0 && info.bytes && info.bytes <= DATA &&
        !simple(HV_MAP, vm, 0, (info.bytes + 4095) / 4096, HV_RAM_READ | HV_RAM_EXEC) &&
        !simple(HV_MAP, vm, DATA, 8 + (cpu_limit > 2 ? cpu_limit - 2 : 0), HV_RAM_READ | HV_RAM_WRITE);
    unsigned char buffer[UOS_HV_TRANSFER];
    for (size_t at = 0; ok && at < info.bytes;) {
        size_t left = info.bytes - at;
        if (left > sizeof(buffer)) { left = sizeof(buffer); }
        ok = uos_read((uint64_t)file, buffer, left) == (int64_t)left && transfer(HV_WRITE, vm, at, buffer, left);
        at += left;
    }
    if (uos_close((uint64_t)file)) { ok = false; }
    struct uos_hv_call io = {
        .op = HV_SET_REGS, .handle = vm, .data.regs = {.x = {mode}, .pc = 0, .pstate = 0x3c5, .sp1 = STACK}};
    return ok && !invoke(&io);
}

enum { NESTED_RAM = 32 * 1024 * 1024 };
static uint64_t nested_ram = NESTED_RAM;
static bool nested_monitor;
#define NESTED_BASE UINT64_C(0x40000000)
struct guest_segment {
    uint64_t address, offset, file, memory;
    unsigned rights;
};

static bool nested_segment(const unsigned char *header, uint64_t total, struct guest_segment *s)
{
    unsigned flags = (unsigned)obj_get(header + 4, 4);
    *s = (struct guest_segment){
        .offset = obj_get(header + 8, 8),
        .address = obj_get(header + 24, 8),
        .file = obj_get(header + 32, 8),
        .memory = obj_get(header + 40, 8),
        .rights = flags == 5 ? HV_RAM_READ | HV_RAM_EXEC : HV_RAM_READ | HV_RAM_WRITE};
    return obj_get(header, 4) == 1 && (flags == 5 || flags == 6) && s->address == obj_get(header + 16, 8) &&
        s->address >= NESTED_BASE + UOS_HV_PAGE && s->address < NESTED_BASE + nested_ram &&
        !(s->address % UOS_HV_PAGE) && s->memory && s->memory <= NESTED_BASE + nested_ram - s->address &&
        s->file <= s->memory && s->offset <= total && s->file <= total - s->offset;
}

static bool map_span(uint64_t vm, uint64_t first, uint64_t end, unsigned rights)
{
    if (first == end) { return true; }
    int64_t error = simple(HV_MAP, vm, first, (end - first) / UOS_HV_PAGE, rights);
    if (error) { printf("ourvm: map at %llx failed (%lld)\n", (unsigned long long)first, (long long)error); }
    return !error;
}

static bool read_at(unsigned file, void *buffer, size_t bytes, uint64_t offset)
{
    return uos_nfd_seek(file, (int64_t)offset, UOS_SEEK_SET) == (int64_t)offset &&
        uos_nfd_read(file, buffer, bytes) == (int64_t)bytes;
}

static bool load_nested(uint64_t vm, unsigned file)
{
    unsigned char header[64], phdr[112];
    int64_t length = uos_nfd_seek(file, 0, UOS_SEEK_END);
    if (length < (int64_t)sizeof(header) || !read_at(file, header, sizeof(header), 0) ||
        obj_get(header, 8) != UINT64_C(0x00010102464c457f) || obj_get(header + 16, 4) != 0x00b70002 ||
        obj_get(header + 20, 4) != 1 || obj_get(header + 52, 2) != 64 || obj_get(header + 54, 2) != 56 ||
        obj_get(header + 56, 2) != 2) {
        return false;
    }
    uint64_t at = obj_get(header + 32, 8), entry = obj_get(header + 24, 8), total = (uint64_t)length;
    if (at < 64 || at > total || sizeof(phdr) > total - at || !read_at(file, phdr, sizeof(phdr), at)) { return false; }
    struct guest_segment segments[2];
    if (!nested_segment(phdr, total, &segments[0]) || !nested_segment(phdr + 56, total, &segments[1]) ||
        segments[0].rights != (HV_RAM_READ | HV_RAM_EXEC) || segments[1].rights != (HV_RAM_READ | HV_RAM_WRITE) ||
        (entry & 3) || entry < segments[0].address || entry - segments[0].address >= segments[0].file) {
        return false;
    }
    uint64_t cursor = NESTED_BASE;
    for (unsigned i = 0; i < 2; ++i) {
        const struct guest_segment *s = &segments[i];
        uint64_t end = (s->address + s->memory + UOS_HV_PAGE - 1) & ~(uint64_t)(UOS_HV_PAGE - 1);
        if (s->address < cursor || !map_span(vm, cursor, s->address, HV_RAM_READ | HV_RAM_WRITE) ||
            !map_span(vm, s->address, end, s->rights)) {
            return false;
        }
        cursor = end;
        if (!s->file) { continue; }
        struct uos_hv_call load = {
            .op = HV_LOAD_SEGMENT, .handle = vm, .a = (uint64_t)file, .b = s->offset, .c = s->file};
        memcpy(load.data.raw, &s->address, sizeof(s->address));
        int64_t error = invoke(&load);
        if (error) {
            printf("ourvm: segment %u load failed (%lld)\n", i, (long long)error);
            return false;
        }
    }
    /* The guest's stage-1 tables set execute permissions for its user pages. */
    struct uos_hv_call fdt = {.op = HV_FDT, .handle = vm, .a = NESTED_BASE, .b = NESTED_BASE, .c = nested_ram};
    fdt.data.raw[0] = nested_monitor;
    if (!map_span(vm, cursor, NESTED_BASE + nested_ram, HV_RAM_READ | HV_RAM_WRITE | HV_RAM_GUEST_MMU) ||
        invoke(&fdt)) {
        return false;
    }
    struct uos_hv_call regs = {
        .op = HV_SET_REGS, .handle = vm, .data.regs = {.x = {NESTED_BASE}, .pc = entry, .pstate = 0x3c5}};
    return !invoke(&regs);
}

static unsigned step(uint64_t vm)
{
    if (group_console) {
        struct uos_hv_call group = {.op = HV_GROUP_ROUND, .a = 2000};
        return !invoke(&group) && group.b ? HV_EXIT_BUDGET : 0;
    }
    struct uos_hv_call io = {.op = HV_RUN, .handle = vm, .a = 2000};
    return invoke(&io) ? 0 : (unsigned)io.b;
}

static bool event(uint64_t vm, struct uos_hv_event *event)
{
    struct uos_hv_call io = {.op = HV_EVENT, .handle = vm};
    if (invoke(&io)) { return false; }
    *event = io.data.event;
    return true;
}

static size_t receive(uint64_t vm, char *buf, size_t capacity)
{
    if (capacity > UOS_HV_TRANSFER) { capacity = UOS_HV_TRANSFER; }
    struct uos_hv_call io = {.op = HV_CONSOLE_OUT, .handle = vm, .b = capacity};
    if (invoke(&io) || io.b > capacity) { return 0; }
    memcpy(buf, io.data.raw, (size_t)io.b);
    return (size_t)io.b;
}

static bool wait_output(uint64_t vm, const char *expected, const char *prompt, unsigned timeout_ms)
{
    char output[4096];
    size_t got = 0;
    int64_t until = uos_time_ms() + timeout_ms;
    while (uos_time_ms() < until && got < sizeof(output) - 1) {
        unsigned reason = step(vm);
        if (reason == HV_EXIT_FAULT || !reason) {
            struct uos_hv_event report;
            while (event(vm, &report)) {
                if (report.reason == HV_EXIT_FAULT) {
                    printf(
                        "ourvm: guest fault pc=%llx esr=%llx ipa=%llx\n", (unsigned long long)report.pc,
                        (unsigned long long)report.esr, (unsigned long long)report.ipa);
                }
            }
            return false;
        }
        size_t cap = sizeof(output) - 1 - got;
        if (cap > UOS_HV_TRANSFER) { cap = UOS_HV_TRANSFER; }
        got += receive(vm, output + got, cap);
        output[got] = 0;
        const char *found = strstr(output, expected);
        if (found && (!prompt || strstr(found + strlen(expected), prompt))) {
            uos_puts(output);
            return true;
        }
        if (strstr(output, "FAIL:") || reason == HV_EXIT_HALT) { break; }
        (void)uos_sleep_ms(1);
    }
    output[got] = 0;
    printf("\nourvm: missing guest output %s, received %s\n", expected, output);
    struct uos_hv_call state = {.op = HV_GET_REGS, .handle = vm};
    if (!invoke(&state)) {
        printf(
            "ourvm: guest pc=%llx pstate=%llx x0=%llx\n", (unsigned long long)state.data.regs.pc,
            (unsigned long long)state.data.regs.pstate, (unsigned long long)state.data.regs.x[0]);
    }
    struct uos_hv_call sec = {.op = HV_GET_REGS, .handle = vm, .a = 1};
    if (!invoke(&sec)) {
        printf(
            "ourvm: sec pc=%llx pstate=%llx x0=%llx x1=%llx x2=%llx x3=%llx\n", (unsigned long long)sec.data.regs.pc,
            (unsigned long long)sec.data.regs.pstate, (unsigned long long)sec.data.regs.x[0],
            (unsigned long long)sec.data.regs.x[1], (unsigned long long)sec.data.regs.x[2],
            (unsigned long long)sec.data.regs.x[3]);
    }
    return false;
}

static bool wait_text(uint64_t vm, const char *expected) { return wait_output(vm, expected, NULL, 3500); }

static bool send_text(uint64_t vm, const char *text)
{ return transfer(HV_CONSOLE_IN, vm, 0, (void *)text, strlen(text)); }

static bool halt(uint64_t vm)
{
    int64_t until = uos_time_ms() + 2000;
    while (uos_time_ms() < until) {
        unsigned reason = step(vm);
        if (reason == HV_EXIT_HALT) {
            struct uos_hv_event row;
            while (event(vm, &row)) {
                if (row.reason == HV_EXIT_HALT) { return row.value == 0; }
            }
            return false;
        }
        if (reason == HV_EXIT_FAULT || !reason) { return false; }
    }
    return false;
}

#define CHECK(ok) \
    do { \
        if (!(ok)) { \
            printf("ourvm: check failed at line %d\n", __LINE__); \
            return 1; \
        } \
    } while (0)

static unsigned char *anon(void)
{
    int64_t addr = uos_mmap(NULL, 4096, UOS_READ | UOS_WRITE, UOS_MAP_PRIVATE | UOS_MAP_ANON, 0, 0);
    return addr < 0 ? NULL : (void *)(uintptr_t)addr;
}

static bool read_byte(unsigned fd)
{
    char c;
    struct uos_poll_fd ready = {.fd = fd, .events = UOS_EVENT_READ};
    return uos_poll(&ready, 1, 2500) > 0 && uos_nfd_read(fd, &c, 1) == 1 && c == 'x';
}

static int check_process_merge(void)
{
    int pipe[2], answer[2];
    CHECK(!uos_pipe(pipe, 0) && !uos_pipe(answer, 0));
    int64_t pid = uos_fork();
    if (!pid) {
        (void)uos_nfd_close(pipe[0]);
        (void)uos_nfd_close(answer[1]);
        unsigned char *page = anon();
        if (!page) { exit(1); }
        *page = 42;
        bool ok = uos_nfd_write(pipe[1], "x", 1) == 1 && read_byte(answer[0]) && *page == 42;
        *page = 77;
        exit(ok && !uos_munmap(page, 4096) ? 0 : 1);
    }
    CHECK(pid > 0);
    (void)uos_nfd_close(pipe[1]);
    (void)uos_nfd_close(answer[0]);
    unsigned char *page = anon();
    CHECK(page && read_byte(pipe[0]));
    *page = 42;
    struct uos_hv_call io = {.op = HV_MERGE_PROCESSES, .a = (uint64_t)uos_getpid(), .b = (uint64_t)pid};
    CHECK(!invoke(&io) && io.c >= 1);
    *page = 17;
    CHECK(uos_nfd_write(answer[1], "x", 1) == 1 && !uos_wait((uint64_t)pid) && *page == 17);
    CHECK(!uos_munmap(page, 4096) && !uos_nfd_close(pipe[0]) && !uos_nfd_close(answer[1]));
    return 0;
}

static int check_large_guest(void)
{
    const uint64_t base = 0x40000000, tail = base + 1099 * UOS_HV_PAGE;
    uint64_t vm = new_guest();
    CHECK(vm && !simple(HV_MAP, vm, base, 1100, HV_RAM_READ | HV_RAM_WRITE));
    struct uos_hv_call fdt = {.op = HV_FDT, .handle = vm, .a = tail, .b = base, .c = 1100 * UOS_HV_PAGE};
    unsigned char data[8], want[8] = {0xd0, 0x0d, 0xfe, 0xed, 0, 0, 0, 0};
    CHECK(!invoke(&fdt) && fdt.b > 512 && transfer(HV_READ, vm, tail, data, sizeof(data)));
    CHECK(!memcmp(data, want, 4));
    CHECK(!simple(HV_DESTROY, vm, 0, 0, 0));
    uos_puts("PASS: OurHV mapped more than 1024 pages and generated its guest FDT.\n");
    return 0;
}

static bool reopen_checkpoint(uint64_t *vm, const char *checkpoint)
{
    if (!path_call(HV_SAVE, *vm, checkpoint, NULL) || simple(HV_DESTROY, *vm, 0, 0, 0)) { return false; }
    *vm = 0;
    return path_call(HV_LOAD, 0, checkpoint, vm);
}

static bool check_network(const char *image, const char *checkpoint)
{
    if (checkpoint) {
        int64_t file = uos_open(checkpoint, UOS_WRITE | UOS_CREATE | UOS_EXCL);
        if (file < 0 || uos_close((uint64_t)file)) { return false; }
    }
    uint64_t vm = new_guest();
    bool ok = vm && !simple(HV_NET_ENABLE, vm, 1, 0, 0) && launch(vm, image, 0) && wait_text(vm, "OurOS guest shell") &&
        send_text(vm, "net\n") && wait_text(vm, "guest net ready");
    const unsigned length = 600;
    for (unsigned off = 0; ok && off < length;) {
        unsigned bytes = length - off < UOS_HV_TRANSFER ? length - off : UOS_HV_TRANSFER;
        struct uos_hv_call io = {.op = HV_NET_PUSH, .handle = vm, .a = length, .b = off, .c = bytes};
        for (unsigned i = 0; i < bytes; ++i) { io.data.raw[i] = (unsigned char)((off + i) * 31u + 7); }
        ok = !invoke(&io);
        if (ok && !off && checkpoint) { ok = reopen_checkpoint(&vm, checkpoint); }
        off += bytes;
    }
    if (ok) { ok = wait_text(vm, "PASS: guest VirtIO-net chains and IRQ."); }
    for (unsigned off = 0; ok && off < length;) {
        struct uos_hv_call io = {.op = HV_NET_POP, .handle = vm, .a = off, .b = UOS_HV_TRANSFER};
        if (invoke(&io) || !io.b || io.b > sizeof(io.data.raw) || io.c != length || io.b > length - off) {
            ok = false;
            break;
        }
        for (unsigned i = 0; i < io.b; ++i) {
            unsigned char want = (unsigned char)((off + i) * 31u + 7);
            if (!off && !i) { want ^= 0x42; }
            if (io.data.raw[i] != want) {
                ok = false;
                break;
            }
        }
        if (ok && !off && checkpoint) { ok = reopen_checkpoint(&vm, checkpoint); }
        off += (unsigned)io.b;
    }
    if (ok) { ok = send_text(vm, "quit\n") && halt(vm); }
    if (vm && simple(HV_DESTROY, vm, 0, 0, 0)) { ok = false; }
    if (checkpoint && (uos_remove(checkpoint, 0) || uos_sync())) { ok = false; }
    return ok;
}

static bool check_smp(const char *image)
{
    uint64_t vm = new_guest();
    bool ok = vm && launch(vm, image, 0) && wait_text(vm, "OurOS guest shell") && send_text(vm, "cpusmp\n") &&
        wait_output(vm, "PASS: guest true SMP ping-pong.", NULL, 10000) && send_text(vm, "quit\n") && halt(vm);
    if (vm && simple(HV_DESTROY, vm, 0, 0, 0)) { ok = false; }
    return ok;
}

static bool check_nat(const char *image, const char *ext_ip, const char *udp_port, const char *tcp_port)
{
    uint64_t vm = new_guest();
    if (!vm || simple(HV_NET_ENABLE, vm, 2, 0, 0)) {
        if (vm) { (void)simple(HV_DESTROY, vm, 0, 0, 0); }
        return false;
    }
    bool ok = simple(HV_NET_PUSH, vm, 64, 0, 14) < 0 && simple(HV_NET_POP, vm, 0, 64, 0) < 0 && launch(vm, image, 0) &&
        wait_text(vm, "OurOS guest shell");
    if (ok) {
        char cmd[96];
        snprintf(cmd, sizeof(cmd), "nat %s %s %s\n", ext_ip, udp_port, tcp_port);
        ok = send_text(vm, cmd) && wait_output(vm, "PASS: guest NAT DHCP, ICMP, UDP and TCP.", NULL, 15000) &&
            send_text(vm, "quit\n") && halt(vm);
    }
    if (vm && simple(HV_DESTROY, vm, 0, 0, 0)) { ok = false; }
    return ok;
}

static bool check_nat_peer(const char *image)
{
    uint64_t vm[2] = {new_guest(), new_guest()};
    bool ok = vm[0] && vm[1];
    for (unsigned i = 0; ok && i < 2; ++i) {
        ok = !simple(HV_NET_ENABLE, vm[i], 2, 0, 0) && launch(vm[i], image, 0) && wait_text(vm[i], "OurOS guest shell");
    }
    if (ok) {
        ok = send_text(vm[1], "natpeer listen\n") && wait_text(vm[1], "guest natpeer ready") &&
            send_text(vm[0], "natpeer 10.77.0.11\n");
    }
    char output[2][256] = {{0}};
    size_t used[2] = {0};
    unsigned complete = 0;
    for (unsigned round = 0; ok && complete != 3 && round < 500; ++round) {
        ok = !simple(HV_ROUND, 0, 2000, 0, 0);
        for (unsigned i = 0; ok && i < 2; ++i) {
            if (complete & (1u << i)) { continue; }
            used[i] += receive(vm[i], output[i] + used[i], sizeof(output[i]) - 1 - used[i]);
            output[i][used[i]] = 0;
            if (strstr(output[i], "FAIL:") || used[i] == sizeof(output[i]) - 1) {
                ok = false;
            } else if (strstr(output[i], "PASS: guest NAT peer UDP.")) {
                complete |= 1u << i;
            }
        }
    }
    for (unsigned i = 0; i < 2; ++i) {
        if (vm[i] && simple(HV_DESTROY, vm[i], 0, 0, 0)) { ok = false; }
    }
    return ok && complete == 3;
}

static bool check_link(const char *image)
{
    uint64_t vm[2] = {new_guest(), new_guest()};
    bool ok = vm[0] && vm[1];
    for (unsigned i = 0; ok && i < 2; ++i) {
        ok = !simple(HV_NET_ENABLE, vm[i], 1, 0, 0) && launch(vm[i], image, 0) && wait_text(vm[i], "OurOS guest shell");
    }
    if (ok) {
        ok = !simple(HV_NET_LINK, vm[0], vm[1], 0, 0) && send_text(vm[0], "netpeer\n") && send_text(vm[1], "net\n");
    }
    char output[2][256] = {{0}};
    size_t used[2] = {0};
    unsigned complete = 0;
    for (unsigned round = 0; ok && complete != 3 && round < 500; ++round) {
        ok = !simple(HV_ROUND, 0, 2000, 0, 0);
        for (unsigned i = 0; ok && i < 2; ++i) {
            if (complete & (1u << i)) { continue; }
            used[i] += receive(vm[i], output[i] + used[i], sizeof(output[i]) - 1 - used[i]);
            output[i][used[i]] = 0;
            if (strstr(output[i], "FAIL:") || used[i] == sizeof(output[i]) - 1) {
                ok = false;
            } else if (strstr(output[i], "PASS: guest VirtIO-net chains and IRQ.")) {
                complete |= 1u << i;
            }
        }
    }
    for (unsigned i = 0; i < 2; ++i) {
        if (vm[i] && simple(HV_DESTROY, vm[i], 0, 0, 0)) { ok = false; }
    }
    return ok && complete == 3;
}

static bool load_kernel_file(uint64_t vm, const char *image)
{
    int64_t file = uos_nfd_open(image, UOS_READ);
    if (file < 0) { return false; }
    bool ok = load_nested(vm, (unsigned)file);
    if (uos_nfd_close((unsigned)file)) { ok = false; }
    uos_puts(ok ? "ourvm: nested kernel ELF mapped\n" : "ourvm: failed to map the nested kernel ELF\n");
    return ok;
}

static bool check_kernel(const char *image, const char *disk)
{
    uint64_t vm = new_guest();
    bool ok = vm && (!disk || path_call(HV_DISK, vm, disk, NULL)) && load_kernel_file(vm, image);
    bool reached = false;
    char output[UOS_HV_TRANSFER + 1], line[256];
    unsigned used = 0;
    if (ok && disk) { reached = wait_output(vm, "OurOS EL0 shell", "user:/$ ", 30000); }
    for (unsigned i = 0; ok && !disk && i < 5000 && !reached; ++i) {
        unsigned reason = step(vm);
        size_t n = receive(vm, output, UOS_HV_TRANSFER);
        if (n) { (void)uos_write(output, n); }
        for (size_t j = 0; j < n; ++j) {
            if (output[j] == '\r') { continue; }
            if (output[j] == '\n') {
                line[used] = 0;
                used = 0;
                if (!strncmp(line, "Kernel monitor ready.", 21)) { reached = true; }
            } else if (used + 1 < sizeof(line)) {
                line[used++] = output[j];
            }
        }
        if (!reason || reason == HV_EXIT_FAULT) {
            struct uos_hv_event error;
            while (event(vm, &error)) {
                if (error.reason == HV_EXIT_FAULT) {
                    printf(
                        "ourvm: nested fault pc=%llx esr=%llx ipa=%llx\n", (unsigned long long)error.pc,
                        (unsigned long long)error.esr, (unsigned long long)error.ipa);
                }
            }
            ok = false;
        }
    }
    if (ok && reached && !disk) { ok = send_text(vm, "echo ourhv-pty-ok\r") && wait_text(vm, "\nourhv-pty-ok"); }
    if (ok && reached && disk) {
        ok = send_text(vm, "run /boot/HELLO.ELF\r") &&
            wait_output(vm, "Hello from an OurOS EL0 application.", "user:/$ ", 15000) &&
            send_text(vm, "cat /data/docs/replay.txt\r") && wait_output(vm, "v7-replayed-payload", "user:/$ ", 15000);
    }
    if (vm && simple(HV_DESTROY, vm, 0, 0, 0)) { ok = false; }
    return ok && reached;
}

static int check(const char *image)
{
    CHECK(!check_large_guest());
    const char *disk = "/data/hvtest.img", *snap = "/data/hvtest.cp";
    unsigned char zero[512] = {0};
    int64_t file = uos_open(disk, UOS_WRITE | UOS_CREATE | UOS_EXCL);
    CHECK(file >= 0);
    CHECK(uos_write_file((uint64_t)file, zero, sizeof(zero)) == sizeof(zero) && !uos_close((uint64_t)file));
    file = uos_open(snap, UOS_WRITE | UOS_CREATE | UOS_EXCL);
    CHECK(file >= 0 && !uos_close((uint64_t)file));
    uint64_t a = new_guest(), b = new_guest();
    CHECK(a && b && a != b && launch(a, image, 0) && launch(b, image, 1));
    CHECK(path_call(HV_DISK, a, disk, NULL));
    CHECK(simple(HV_MAP, a, HV_GICD, 1, HV_RAM_READ | HV_RAM_WRITE) < 0);
    CHECK(simple(HV_MAP, a, DATA, 1, HV_RAM_READ | HV_RAM_WRITE) < 0);
    CHECK(simple(HV_MAP, a, 0x20000, 1, HV_RAM_READ | HV_RAM_WRITE | HV_RAM_EXEC) < 0);
    struct uos_hv_call round = {.op = HV_ROUND, .a = 2000};
    CHECK(!invoke(&round) && round.b == 2);
    CHECK(step(b) == HV_EXIT_BUDGET);
    CHECK(wait_text(a, "OurOS guest shell"));
    CHECK(send_text(a, "read\n") && wait_text(a, "sector=00"));
    CHECK(send_text(a, "inc\n") && wait_text(a, "sector=01"));
    CHECK(send_text(a, "irq\n") && wait_text(a, "virtual timer IRQ delivered"));
    CHECK(send_text(a, "save\n") && wait_text(a, "guest checkpoint ready"));
    bool staged = false;
    for (unsigned i = 0; !staged && i < 100; ++i) {
        struct uos_hv_event item;
        while (event(a, &item)) {
            if (item.reason == HV_EXIT_HVC && item.value == 0x4350) {
                staged = true;
                break;
            }
        }
        if (!staged) { (void)step(a); }
    }
    CHECK(staged && path_call(HV_SAVE, a, snap, NULL));
    struct uos_hv_call regs = {.op = HV_GET_REGS, .handle = a};
    CHECK(!invoke(&regs));
    uint64_t pc = regs.data.regs.pc;
    CHECK(!simple(HV_DESTROY, a, 0, 0, 0) && !simple(HV_DESTROY, b, 0, 0, 0));
    uint64_t loaded = 0;
    CHECK(path_call(HV_LOAD, 0, snap, &loaded));
    regs = (struct uos_hv_call){.op = HV_GET_REGS, .handle = loaded};
    CHECK(!invoke(&regs) && regs.data.regs.pc == pc);
    CHECK(wait_text(loaded, "guest resumed") && send_text(loaded, "read\n") && wait_text(loaded, "sector=01"));
    CHECK(send_text(loaded, "quit\n") && halt(loaded) && !simple(HV_DESTROY, loaded, 0, 0, 0));

    a = new_guest();
    b = new_guest();
    CHECK(a && b && launch(a, image, 2) && launch(b, image, 2));
    struct uos_hv_call merge = {.op = HV_MERGE, .handle = a, .a = b};
    CHECK(!invoke(&merge) && merge.b >= 1);
    CHECK(step(a) == HV_EXIT_HVC || step(a) == HV_EXIT_HVC);
    uint64_t value = 0;
    CHECK(transfer(HV_READ, a, COW_WORD, &value, sizeof(value)) && value == 42);
    CHECK(transfer(HV_READ, b, COW_WORD, &value, sizeof(value)) && !value);
    CHECK(!simple(HV_DESTROY, a, 0, 0, 0) && !simple(HV_DESTROY, b, 0, 0, 0));

    CHECK(check_process_merge() == 0);
    file = uos_open(disk, UOS_READ);
    CHECK(
        file >= 0 && uos_read((uint64_t)file, zero, sizeof(zero)) == sizeof(zero) && zero[0] == 1 &&
        !uos_close((uint64_t)file));
    CHECK(!uos_remove(disk, 0) && !uos_remove(snap, 0) && !uos_sync());
    uos_puts("PASS: OurHV round robin, preemption, vGIC, virtio disk/PTY, checkpoint and both CoW domains.\n");
    return 0;
}

static bool envelope_check(const char *base)
{
    const char *image = "/boot/HVGUEST.BIN";
    uint64_t sibling = new_guest();
    bool ok = sibling && launch(sibling, image, 0) && wait_text(sibling, "OurOS guest shell");
    for (unsigned cycle = 0; ok && cycle < 20; ++cycle) {
        struct uos_hv_call io = {.op = HV_CREATE, .a = 16, .b = 1, .c = 1};
        if (invoke(&io)) {
            ok = false;
            break;
        }
        uint64_t guest = io.handle;
        ok = simple(HV_MAP, guest, 0x20000, 17, HV_RAM_READ) != 0 && simple(HV_NET_ENABLE, guest, 1, 0, 0) != 0 &&
            !attach_overlay(guest, base, "/data/hv-denied.ov") && launch(guest, image, 0) &&
            wait_text(guest, "OurOS guest shell") && send_text(guest, "cpulimit\n") &&
            wait_text(guest, "PASS: guest CPU quota.");
        (void)simple(HV_DESTROY, guest, 0, 0, 0);
    }
    ok = ok && send_text(sibling, "irq\n") && wait_text(sibling, "virtual timer IRQ delivered");
    if (sibling) { (void)simple(HV_DESTROY, sibling, 0, 0, 0); }
    return ok;
}

static bool overlay_check(const char *base)
{
    const char *image = "/boot/HVGUEST.BIN", *left = "/data/hv-left.ov", *right = "/data/hv-right.ov";
    uint64_t a = new_guest(), b = new_guest();
    bool ok = a && b && attach_overlay(a, base, left) && !attach_overlay(b, base, left) &&
        attach_overlay(b, base, right) && launch(a, image, 0) && launch(b, image, 0) &&
        wait_text(a, "OurOS guest shell") && wait_text(b, "OurOS guest shell") && send_text(a, "inc\n") &&
        wait_text(a, "sector=01") && send_text(b, "read\n") && wait_text(b, "sector=00") && send_text(b, "inc\n") &&
        wait_text(b, "sector=01") && send_text(b, "inc\n") && wait_text(b, "sector=02") && send_text(a, "read\n") &&
        wait_text(a, "sector=01");
    if (a) { (void)simple(HV_DESTROY, a, 0, 0, 0); }
    if (b) { (void)simple(HV_DESTROY, b, 0, 0, 0); }
    return ok;
}

static bool profile_path(const char *path, const char *root)
{
    if (strncmp(path, root, 6) || !path[6] || strlen(path) >= 128) { return false; }
    for (const char *part = path + 6; *part;) {
        const char *end = part;
        while (*end && *end != '/') { ++end; }
        size_t n = (size_t)(end - part);
        if (!n || (n == 1 && part[0] == '.') || (n == 2 && part[0] == '.' && part[1] == '.')) { return false; }
        if (!*end) { return true; }
        part = end + 1;
    }
    return false;
}
enum { PROFILE_OFF, PROFILE_NAT, PROFILE_FLAT };
struct guest_profile {
    unsigned version, cpus, pages, mode;
    char kernel[128], base[128], overlay[128];
};

static bool profile_valid(const struct guest_profile *p)
{
    return p->version == HV_HARDWARE_VERSION && p->cpus && p->cpus <= HV_MAX_VCPUS && p->pages >= 8192 &&
        p->pages <= 16384 && p->mode <= PROFILE_FLAT && memchr(p->kernel, 0, sizeof(p->kernel)) &&
        memchr(p->base, 0, sizeof(p->base)) && memchr(p->overlay, 0, sizeof(p->overlay)) &&
        profile_path(p->kernel, "/boot/") && profile_path(p->base, "/boot/") && profile_path(p->overlay, "/data/");
}

static bool read_profile(const char *path, struct guest_profile *profile)
{
    char input[384];
    int64_t fd = uos_nfd_open(path, UOS_READ);
    if (fd < 0) { return 0; }
    int64_t count = uos_nfd_read((unsigned)fd, input, sizeof(input));
    int64_t close_status = uos_nfd_close((unsigned)fd);
    if (close_status || count <= 0 || count >= (int64_t)sizeof(input)) { return 0; }
    for (int64_t i = 0; i < count; ++i) {
        if (!input[i]) { return 0; }
        if (input[i] == '\r' || input[i] == '\n' || input[i] == '\t') { input[i] = ' '; }
    }
    input[count] = 0;
    struct app_args args;
    if (!app_args_parse(input, &args) || args.count != 8 || strcmp(args.bytes, "ourhv")) { return false; }
    const char *mode = args.bytes + args.offset[4], *kernel = args.bytes + args.offset[5],
               *base = args.bytes + args.offset[6], *overlay = args.bytes + args.offset[7];
    *profile = (struct guest_profile){0};
    if (!app_args_uint(args.bytes + args.offset[1], UINT32_MAX, &profile->version) ||
        !app_args_uint(args.bytes + args.offset[2], HV_MAX_VCPUS, &profile->cpus) ||
        !app_args_uint(args.bytes + args.offset[3], 16384, &profile->pages) ||
        strlen(kernel) >= sizeof(profile->kernel) || strlen(base) >= sizeof(profile->base) ||
        strlen(overlay) >= sizeof(profile->overlay)) {
        return false;
    }
    if (!strcmp(mode, "nat")) {
        profile->mode = PROFILE_NAT;
    } else if (!strcmp(mode, "flat")) {
        profile->mode = PROFILE_FLAT;
    } else if (strcmp(mode, "off")) {
        return false;
    }
    memcpy(profile->kernel, kernel, strlen(kernel) + 1);
    memcpy(profile->base, base, strlen(base) + 1);
    memcpy(profile->overlay, overlay, strlen(overlay) + 1);
    return profile_valid(profile);
}

static uint64_t launch_config(const struct guest_profile *profile)
{
    bool nat = profile->mode == PROFILE_NAT, flat = profile->mode == PROFILE_FLAT;
    cpu_limit = profile->cpus;
    page_limit = profile->pages;
    device_limit = nat ? 4 : 2;
    nested_ram = (uint64_t)page_limit * UOS_HV_PAGE;
    nested_monitor = !flat;
    uint64_t vm = new_guest();
    if (vm && attach_overlay(vm, profile->base, profile->overlay) &&
        (!nat || (!simple(HV_NET_ENABLE, vm, 2, 0, 0) && !simple(HV_RNG_ENABLE, vm, 0, 0, 0))) &&
        (flat ? launch(vm, profile->kernel, 0) : load_kernel_file(vm, profile->kernel))) {
        return vm;
    }
    if (vm) { (void)simple(HV_DESTROY, vm, 0, 0, 0); }
    return 0;
}

static uint64_t launch_profile(const char *path)
{
    struct guest_profile profile;
    return read_profile(path, &profile) ? launch_config(&profile) : 0;
}
static bool check_group(void)
{
    const char *image = "/boot/HVGUEST.BIN";
    uint64_t a = new_guest(), b = new_guest(), extra = new_guest();
    struct uos_hv_call info_a = {.op = HV_GROUP_INFO, .handle = a}, info_b = {.op = HV_GROUP_INFO, .handle = b};
    int64_t left = a ? simple(HV_GROUP_JOIN, a, 3, 0, 0) : -1;
    int64_t right = b ? simple(HV_GROUP_JOIN, b, 1, 0, 0) : -1;
    int64_t refused = extra ? simple(HV_GROUP_JOIN, extra, 1, 0, 0) : 0;
    bool boot_a = a && launch(a, image, 1), boot_b = b && launch(b, image, 0);
    int64_t direct = a ? simple(HV_RUN, a, 2000, 0, 0) : 0;
    bool ok = !left && !right && refused && boot_a && boot_b && direct;
    if (!ok) {
        printf(
            "ourvm: group setup joins=%lld/%lld/%lld boot=%u/%u direct=%lld\n", (long long)left, (long long)right,
            (long long)refused, (unsigned)boot_a, (unsigned)boot_b, (long long)direct);
    }
    const char *command = "help\n";
    char output[512] = {0};
    size_t used = 0;
    bool replied = false;
    for (unsigned i = 0; ok && i < 200; ++i) {
        struct uos_hv_call round = {.op = HV_GROUP_ROUND, .a = 5000};
        int64_t rc = invoke(&round);
        ok = !rc && round.b == 2 && round.c == 5000;
        if (!ok) {
            printf(
                "ourvm: group round %u status=%lld guests=%llu granted=%llu\n", i, (long long)rc,
                (unsigned long long)round.b, (unsigned long long)round.c);
        }
        if (!replied) {
            used += receive(b, output + used, sizeof(output) - 1 - used);
            output[used] = 0;
            if (command && strstr(output, "OurOS guest shell")) {
                ok = send_text(b, command);
                command = NULL;
            }
            replied = strstr(output, "read | inc | irq") != NULL;
        }
    }
    bool charged = !invoke(&info_a) && !invoke(&info_b);
    ok = ok && replied && charged && info_a.b == 750000 && info_b.b == 250000;
    if (extra) { (void)simple(HV_DESTROY, extra, 0, 0, 0); }
    if (a) { (void)simple(HV_DESTROY, a, 0, 0, 0); }
    if (b) { (void)simple(HV_DESTROY, b, 0, 0, 0); }
    if (ok) {
        uos_puts("PASS: OurHV group grants 750000/250000 usec and interactive reply.\n");
    } else {
        printf(
            "ourvm: group probe grants=%llu/%llu output=%s\n", (unsigned long long)info_a.b,
            (unsigned long long)info_b.b, output);
    }
    return ok;
}

static bool bundle_copy(const char *source, const char *target)
{
    if (profile_path(source, "/boot/")) {
        struct uos_hv_call io = {.op = HV_EXPORT_BOOT_BASE, .a = strlen(source) + 1};
        size_t count = strlen(target) + 1;
        if (io.a + count > sizeof(io.data.raw)) { return false; }
        memcpy(io.data.raw, source, io.a);
        memcpy(io.data.raw + io.a, target, count);
        return !invoke(&io);
    }
    /* One kernel copy, checked and published whole. Copying 512 bytes at a time
     * committed the file system for every write and outran the time limit. */
    return uos_copy(source, target) >= 0;
}
static bool export_bundle(const char *destination, const char *state, const char *base, const char *overlay)
{
    if (!profile_path(destination, "/data/") || strlen(destination) > 100) { return false; }
    char entry[160];
    if (uos_mkdir(destination)) { return false; }
    const char *const names[] = {"state.cp", "base.img", "overlay.ov"};
    const char *const sources[] = {state, base, overlay};
    bool ok = true;
    for (unsigned i = 0; ok && i < 3; ++i) {
        snprintf(entry, sizeof(entry), "%s/%s", destination, names[i]);
        ok = bundle_copy(sources[i], entry);
        if (!ok) { printf("ourvm: could not copy %s\n", names[i]); }
    }
    if (ok) {
        struct uos_hv_call check = {.op = HV_LOAD_PORTABLE, .a = 1};
        memcpy(check.data.raw, destination, strlen(destination) + 1);
        int64_t verified = invoke(&check);
        if (verified) { printf("ourvm: bundle validation failed (%lld)\n", (long long)verified); }
        if (!verified && !uos_sync()) {
            static const char ready[] = "OURHV-BUNDLE-1";
            snprintf(entry, sizeof(entry), "%s/ready", destination);
            if (uos_replace(entry, ready, sizeof(ready) - 1) == (int64_t)sizeof(ready) - 1) { return !uos_sync(); }
        }
    }
    for (unsigned i = 0; i < 3; ++i) {
        snprintf(entry, sizeof(entry), "%s/%s", destination, names[i]);
        (void)uos_remove(entry, 0);
    }
    (void)uos_remove(destination, 1);
    return false;
}

static bool managed_probe(uint64_t target)
{
    uint64_t client = new_guest();
    bool ok = client && !simple(HV_NET_ENABLE, client, 2, 0, 0) && launch(client, "/boot/HVGUEST.BIN", 0);
    char output[256] = {0}, command[48];
    size_t used = 0;
    bool sent = false, complete = false;
    snprintf(command, sizeof(command), "nattcp 10.77.0.%u 7018\n", 9u + (unsigned)(target & 255));
    int64_t until = uos_time_ms() + 15000;
    while (ok && !complete && uos_time_ms() < until && used < sizeof(output) - 1) {
        ok = !simple(HV_ROUND, 0, 2000, 0, 0);
        size_t count = receive(client, output + used, sizeof(output) - 1 - used);
        used += count;
        output[used] = 0;
        char console[UOS_HV_TRANSFER];
        size_t n = receive(target, console, sizeof(console));
        if (n) { (void)uos_write(console, n); }
        if (!sent && strstr(output, "OurOS guest shell")) {
            ok = send_text(client, command);
            sent = true;
        }
        if (strstr(output, "FAIL:")) { ok = false; }
        complete = strstr(output, "PASS: managed guest service echo.") != NULL;
        (void)uos_sleep_ms(1);
    }
    if (client) { (void)simple(HV_DESTROY, client, 0, 0, 0); }
    uos_puts(output);
    return ok && complete;
}

static int interact(uint64_t vm, const char *checkpoint, bool probe)
{
    int64_t mode = uos_terminal_mode();
    if (mode < 0) {
        uos_puts("ourvm: console needs a foreground terminal\n");
        return 1;
    }
    /* The guest console owns echo while the host forwards raw keystrokes. */
    for (unsigned attempt = 0; uos_terminal_set_mode((unsigned)mode & ~(UOS_TTY_ICANON | UOS_TTY_ECHO)); ++attempt) {
        if (attempt == 20 || uos_sleep_ms(10)) {
            uos_puts("ourvm: could not acquire the foreground terminal\n");
            return 1;
        }
    }
    int status = 0;
    uos_puts("Guest console attached. Ctrl+X closes the VM.\n");
    for (;;) {
        unsigned reason = step(vm);
        char data[UOS_HV_TRANSFER];
        size_t n = receive(vm, data, sizeof(data));
        if ((n && uos_write(data, n) != (int64_t)n) || !reason || reason == HV_EXIT_FAULT) {
            status = 1;
            break;
        }
        if (reason == HV_EXIT_HALT) { break; }
        if (reason == HV_EXIT_HVC) {
            struct uos_hv_event item;
            while (event(vm, &item)) {
                if (item.reason != HV_EXIT_HVC || item.value != 0x4350) { continue; }
                if (!checkpoint) {
                    uos_puts("ourvm: supply a checkpoint path when booting to save the guest\n");
                } else if (path_call(HV_SAVE, vm, checkpoint, NULL)) {
                    uos_puts("ourvm: checkpoint committed\n");
                } else {
                    uos_puts("ourvm: checkpoint failed\n");
                }
            }
        }
        int64_t key = uos_readkey(1);
        if (key == 24) { break; }
        if (key == 20 && probe) {
            if (!managed_probe(vm)) { uos_puts("ourvm: managed guest probe failed\n"); }
            continue;
        }
        if (key == 29 && checkpoint) {
            uos_puts(
                path_call(HV_SAVE, vm, checkpoint, NULL) ? "ourvm: checkpoint committed\n"
                                                         : "ourvm: checkpoint failed\n");
            continue;
        }
        if (key >= 0 && key < 128) {
            char c = (char)key;
            (void)transfer(HV_CONSOLE_IN, vm, 0, &c, 1);
        }
    }
    if (uos_terminal_set_mode((unsigned)mode)) { status = 1; }
    return status;
}

static const char inventory_dir[] = "/data/ourhv";
struct inventory_record {
    char magic[8];
    struct guest_profile profile;
    unsigned char base_hash[32], kernel_hash[32];
};

static bool inventory_name(const char *name)
{
    size_t size = strlen(name);
    if (!size || size > 23) { return false; }
    for (size_t i = 0; i < size; ++i) {
        char c = name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || (i && c == '-'))) { return false; }
    }
    return true;
}

static void inventory_path(char path[128], const char *name, const char *suffix)
{ snprintf(path, 128, "%s/%s.%s", inventory_dir, name, suffix); }

static int64_t inventory_read(const char *name, struct inventory_record *record)
{
    char path[128];
    inventory_path(path, name, "vm");
    int64_t fd = uos_nfd_open(path, UOS_READ | UOS_CLOEXEC);
    if (fd < 0) { return fd; }
    char extra;
    if (uos_nfd_read((unsigned)fd, record, sizeof(*record)) != (int64_t)sizeof(*record) ||
        uos_nfd_read((unsigned)fd, &extra, 1) != 0 || memcmp(record->magic, "OUROVM1", 8) ||
        !profile_valid(&record->profile)) {
        (void)uos_nfd_close((unsigned)fd);
        return UOS_ERROR;
    }
    inventory_path(path, name, "ov");
    if (strcmp(path, record->profile.overlay)) {
        (void)uos_nfd_close((unsigned)fd);
        return UOS_ERROR;
    }
    return fd;
}

static bool inventory_verified(const struct inventory_record *record)
{
    unsigned char digest[32];
    return !uos_filehash(record->profile.base, digest) && !memcmp(digest, record->base_hash, sizeof(digest)) &&
        !uos_filehash(record->profile.kernel, digest) && !memcmp(digest, record->kernel_hash, sizeof(digest));
}

static void inventory_print(const char *name, const struct inventory_record *entry)
{
    printf(
        "guest %s profile=v%u cpus=%u pages=%u mode=%s\n", name, entry->profile.version, entry->profile.cpus,
        entry->profile.pages,
        entry->profile.mode == PROFILE_NAT        ? "nat"
            : entry->profile.mode == PROFILE_FLAT ? "flat"
                                                  : "off");
    printf("kernel=%s base=%s overlay=%s\n", entry->profile.kernel, entry->profile.base, entry->profile.overlay);
    uos_puts("base sha256=");
    print_digest(entry->base_hash);
}

static bool inventory_list(const char *name)
{
    struct inventory_record record;
    if (name) {
        int64_t fd = inventory_read(name, &record);
        if (fd < 0) { return false; }
        inventory_print(name, &record);
        return !uos_nfd_close((unsigned)fd);
    }
    struct uos_entry entry;
    uos_puts("OurHV guest inventory v1\n");
    for (unsigned i = 0; uos_readdir(inventory_dir, i, &entry) > 0; ++i) {
        size_t length = strlen(entry.name);
        if (length <= 3 || strcmp(entry.name + length - 3, ".vm")) { continue; }
        entry.name[length - 3] = 0;
        if (inventory_name(entry.name) && !inventory_list(entry.name)) { return false; }
    }
    return true;
}

static int64_t inventory_gate(void)
{
    struct uos_entry entry;
    if (uos_stat(inventory_dir, &entry) && uos_mkdir(inventory_dir)) { return UOS_ERROR; }
    int64_t fd = uos_nfd_open("/data/ourhv/.edit", UOS_WRITE | UOS_CREATE | UOS_CLOEXEC);
    const struct uos_file_lock lock = {.mode = UOS_LOCK_WHOLE | UOS_LOCK_EXCLUSIVE};
    if (fd >= 0 && uos_nfd_lock((unsigned)fd, &lock)) {
        (void)uos_nfd_close((unsigned)fd);
        return UOS_EBUSY;
    }
    return fd;
}

static int64_t inventory_exists(const char *path)
{
    int64_t fd = uos_nfd_open(path, UOS_READ | UOS_CLOEXEC);
    return fd < 0 ? fd : uos_nfd_close((unsigned)fd);
}

static bool inventory_change(const char *action, const char *name, const char *source)
{
    char target[128], overlay[128];
    inventory_path(target, name, "vm");
    inventory_path(overlay, name, "ov");
    int64_t current = inventory_exists(target), disk = inventory_exists(overlay);
    bool update = !strcmp(action, "update"), reclaim = !strcmp(action, "reclaim");
    if (!current && (update || reclaim)) {
        int64_t lease = uos_nfd_open(target, UOS_WRITE | UOS_CLOEXEC);
        if (lease < 0) { return false; }
        const struct uos_file_lock lock = {.mode = UOS_LOCK_WHOLE | UOS_LOCK_EXCLUSIVE};
        bool locked = !uos_nfd_lock((unsigned)lease, &lock);
        if (uos_nfd_close((unsigned)lease) || !locked) { return false; }
    }
    if (reclaim) {
        if (!current && uos_remove(target, 0)) { return false; }
        if (current && current != UOS_ENOENT) { return false; }
        return (!disk ? !uos_remove(overlay, 0) : disk == UOS_ENOENT) && !uos_sync();
    }
    if (update ? current != 0 : current != UOS_ENOENT || disk != UOS_ENOENT) { return false; }
    struct inventory_record record = {.magic = "OUROVM1"};
    if (!strcmp(action, "clone")) {
        int64_t fd = inventory_read(source, &record);
        if (fd < 0 || uos_nfd_close((unsigned)fd)) { return false; }
        printf("Verifying clone base for %s\n", name);
        if (!inventory_verified(&record)) { return false; }
    } else if (!read_profile(source, &record.profile) || uos_filehash(record.profile.base, record.base_hash) ||
               uos_filehash(record.profile.kernel, record.kernel_hash)) {
        return false;
    }
    memcpy(record.profile.overlay, overlay, strlen(overlay) + 1);
    uint64_t probe = launch_config(&record.profile);
    if (!probe || simple(HV_DESTROY, probe, 0, 0, 0)) { return false; }
    return uos_replace(target, &record, sizeof(record)) == (int64_t)sizeof(record) && !uos_sync();
}

struct inventory_limits {
    char magic[8];
    unsigned guests, pages, cpus, devices;
};
static const char limits_path[] = "/data/ourhv/limits";
static const char limits_magic[] = "OUROLIM1";
static bool limits_valid(const struct inventory_limits *l)
{
    return !memcmp(l->magic, limits_magic, sizeof(l->magic)) && l->guests && l->guests <= 2 && l->pages >= 8192 &&
        l->pages <= 32768 && l->cpus && l->cpus <= 4 && l->devices >= 2 && l->devices <= 8;
}
static bool read_limits(struct inventory_limits *l)
{
    *l = (struct inventory_limits){.guests = 2, .pages = 32768, .cpus = 4, .devices = 8};
    memcpy(l->magic, limits_magic, sizeof(l->magic));
    int64_t fd = uos_nfd_open(limits_path, UOS_READ | UOS_CLOEXEC);
    if (fd == UOS_ENOENT) { return true; }
    if (fd < 0) { return false; }
    char extra;
    bool ok = uos_nfd_read((unsigned)fd, l, sizeof(*l)) == (int64_t)sizeof(*l) &&
        uos_nfd_read((unsigned)fd, &extra, 1) == 0 && limits_valid(l);
    return !uos_nfd_close((unsigned)fd) && ok;
}
static bool inventory_limits(const char *input)
{
    struct inventory_limits l;
    if (!input) {
        if (!read_limits(&l)) { return false; }
    } else {
        struct app_args args;
        l = (struct inventory_limits){0};
        memcpy(l.magic, limits_magic, sizeof(l.magic));
        if (!app_args_parse(input, &args) || args.count != 4 ||
            !app_args_uint(args.bytes + args.offset[0], 2, &l.guests) ||
            !app_args_uint(args.bytes + args.offset[1], 32768, &l.pages) ||
            !app_args_uint(args.bytes + args.offset[2], 4, &l.cpus) ||
            !app_args_uint(args.bytes + args.offset[3], 8, &l.devices) || !limits_valid(&l) ||
            uos_replace(limits_path, &l, sizeof(l)) != (int64_t)sizeof(l) || uos_sync()) {
            return false;
        }
    }
    printf("Inventory limits guests=%u pages=%u cpus=%u devices=%u\n", l.guests, l.pages, l.cpus, l.devices);
    return true;
}
struct migration_manifest {
    char magic[8];
    struct inventory_record record;
    unsigned char overlay_hash[32];
    uint32_t has_overlay;
};
static const char migration_magic[] = "OUROVMX1";
static bool inventory_migrate(bool importing, const char *name, const char *bundle)
{
    if (!profile_path(bundle, "/data/") || strlen(bundle) > 100) { return false; }
    char manifest_path[128], payload[128], ready_path[128], target[128], overlay[128];
    snprintf(manifest_path, sizeof(manifest_path), "%s/manifest", bundle);
    snprintf(payload, sizeof(payload), "%s/overlay.ov", bundle);
    snprintf(ready_path, sizeof(ready_path), "%s/ready", bundle);
    inventory_path(target, name, "vm");
    inventory_path(overlay, name, "ov");
    struct migration_manifest m = {0};
    memcpy(m.magic, migration_magic, sizeof(m.magic));
    unsigned char digest[32];
    if (!importing) {
        int64_t fd = inventory_read(name, &m.record);
        if (fd < 0) { return false; }
        int64_t disk = inventory_exists(overlay);
        if (uos_nfd_close((unsigned)fd) || !inventory_verified(&m.record) || (disk && disk != UOS_ENOENT) ||
            uos_mkdir(bundle)) {
            return false;
        }
        m.has_overlay = disk == 0;
        return (!m.has_overlay ||
                (!uos_filehash(overlay, m.overlay_hash) && bundle_copy(overlay, payload) &&
                 !uos_filehash(payload, digest) && !memcmp(digest, m.overlay_hash, 32))) &&
            !uos_sync() && uos_replace(manifest_path, &m, sizeof(m)) == (int64_t)sizeof(m) && !uos_sync() &&
            !uos_filehash(manifest_path, digest) &&
            uos_replace(ready_path, digest, sizeof(digest)) == (int64_t)sizeof(digest) && !uos_sync();
    }
    if (inventory_exists(target) != UOS_ENOENT || inventory_exists(overlay) != UOS_ENOENT) { return false; }
    unsigned char ready[32];
    int64_t ready_fd = uos_nfd_open(ready_path, UOS_READ | UOS_CLOEXEC);
    if (ready_fd < 0) { return false; }
    char trailing;
    bool complete = uos_nfd_read((unsigned)ready_fd, ready, sizeof(ready)) == (int64_t)sizeof(ready) &&
        uos_nfd_read((unsigned)ready_fd, &trailing, 1) == 0;
    if (uos_nfd_close((unsigned)ready_fd) || !complete || uos_filehash(manifest_path, digest) ||
        memcmp(ready, digest, sizeof(digest))) {
        return false;
    }
    int64_t fd = uos_nfd_open(manifest_path, UOS_READ | UOS_CLOEXEC);
    if (fd < 0) { return false; }
    char extra;
    size_t header_bytes = sizeof(m) - sizeof(m.has_overlay);
    bool valid = uos_nfd_read((unsigned)fd, &m, header_bytes) == (int64_t)header_bytes &&
        uos_nfd_read((unsigned)fd, &m.has_overlay, sizeof(m.has_overlay)) == (int64_t)sizeof(m.has_overlay) &&
        uos_nfd_read((unsigned)fd, &extra, 1) == 0;
    if (uos_nfd_close((unsigned)fd) || !valid || memcmp(m.magic, migration_magic, sizeof(m.magic)) ||
        memcmp(m.record.magic, "OUROVM1", 8) || !profile_valid(&m.record.profile) || !inventory_verified(&m.record) ||
        m.has_overlay > 1 ||
        (m.has_overlay ? (uos_filehash(payload, digest) || memcmp(digest, m.overlay_hash, 32))
                       : inventory_exists(payload) != UOS_ENOENT)) {
        return false;
    }
    memcpy(m.record.profile.overlay, overlay, strlen(overlay) + 1);
    bool ok = !m.has_overlay ||
        (bundle_copy(payload, overlay) && !uos_filehash(overlay, digest) && !memcmp(digest, m.overlay_hash, 32));
    uint64_t probe = ok ? launch_config(&m.record.profile) : 0;
    ok = probe && !simple(HV_DESTROY, probe, 0, 0, 0) && !uos_sync();
    if (ok) {
        ok = uos_replace(target, &m.record, sizeof(m.record)) == (int64_t)sizeof(m.record);
        if (ok) { return !uos_sync(); }
    }
    (void)uos_remove(overlay, 0);
    return false;
}

struct inventory_guest {
    const char *name;
    uint64_t vm;
    int64_t lease;
    bool paused;
    struct guest_profile profile;
};

static void inventory_stop(struct inventory_guest *g)
{
    if (g->vm) {
        (void)simple(HV_DESTROY, g->vm, 0, 0, 0);
        g->vm = 0;
    }
    if (g->lease >= 0) {
        (void)uos_nfd_close((unsigned)g->lease);
        g->lease = -1;
    }
}

static void inventory_charges(const struct inventory_guest *guests, unsigned count)
{
    unsigned running = 0, pages = 0, cpus = 0, devices = 0;
    for (unsigned i = 0; i < count; ++i) {
        if (!guests[i].vm) { continue; }
        ++running;
        pages += guests[i].profile.pages;
        cpus += guests[i].profile.cpus;
        devices += guests[i].profile.mode == PROFILE_NAT ? 4 : 2;
    }
    printf("Inventory charges guests=%u pages=%u cpus=%u devices=%u\n", running, pages, cpus, devices);
}

static int inventory_run(const char *first, const char *second)
{
    struct inventory_guest guests[2] = {{.name = first, .lease = -1}, {.name = second, .lease = -1}};
    unsigned count = second ? 2 : 1, selected = 0;
    int64_t mode = uos_terminal_mode();
    if (mode < 0 || (second && !strcmp(first, second))) { return 1; }
    int status = 1;
    int64_t gate = inventory_gate();
    if (gate < 0) { return 1; }
    struct inventory_limits limits;
    unsigned pages = 0, cpus = 0, devices = 0;
    if (!read_limits(&limits)) { goto done; }
    for (unsigned i = 0; i < count; ++i) {
        struct inventory_record record;
        guests[i].lease = inventory_read(guests[i].name, &record);
        const struct uos_file_lock lock = {.mode = UOS_LOCK_WHOLE | UOS_LOCK_SHARED};
        if (guests[i].lease < 0 || uos_nfd_lock((unsigned)guests[i].lease, &lock) || !inventory_verified(&record)) {
            goto done;
        }
        guests[i].profile = record.profile;
        pages += record.profile.pages;
        cpus += record.profile.cpus;
        devices += record.profile.mode == PROFILE_NAT ? 4 : 2;
    }
    if (count > limits.guests || pages > limits.pages || cpus > limits.cpus || devices > limits.devices) {
        uos_puts("Inventory admission refused.\n");
        goto done;
    }
    for (unsigned i = 0; i < count; ++i) {
        guests[i].vm = launch_config(&guests[i].profile);
        if (!guests[i].vm) { goto done; }
    }
    inventory_charges(guests, count);
    if (uos_terminal_set_mode((unsigned)mode & ~(UOS_TTY_ICANON | UOS_TTY_ECHO))) { goto done; }
    printf("Inventory console %s. Ctrl+N selects, Ctrl+P pauses or resumes, Ctrl+S stops, Ctrl+X exits.\n", first);
    status = 0;
    while (guests[0].vm || guests[1].vm) {
        for (unsigned i = 0; i < count; ++i) {
            struct inventory_guest *g = &guests[i];
            if (!g->vm || g->paused) { continue; }
            unsigned reason = step(g->vm);
            if (!reason || reason == HV_EXIT_FAULT) { status = 1; }
            if (!reason || reason == HV_EXIT_FAULT || reason == HV_EXIT_HALT) {
                inventory_stop(g);
            } else if (i == selected) {
                char bytes[UOS_HV_TRANSFER];
                size_t n = receive(g->vm, bytes, sizeof(bytes));
                if (n) { (void)uos_write(bytes, n); }
            }
        }
        int64_t key = uos_readkey(1);
        struct inventory_guest *g = &guests[selected];
        if (key == 24) { break; }
        if (key == 14 && count == 2) {
            selected ^= 1u;
            printf("Selected %s\n", guests[selected].name);
        } else if (key == 19 && g->vm) {
            inventory_stop(g);
            printf("Stopped %s\n", g->name);
            inventory_charges(guests, count);
        } else if (key == 16 && g->vm) {
            g->paused = !g->paused;
            printf("%s %s\n", g->paused ? "Paused" : "Resumed", g->name);
        } else if (g->vm && !g->paused && key >= 0 && key < 128) {
            char byte = (char)key;
            (void)transfer(HV_CONSOLE_IN, g->vm, 0, &byte, 1);
        }
    }
    if (uos_terminal_set_mode((unsigned)mode)) { status = 1; }
done:
    for (unsigned i = 0; i < count; ++i) { inventory_stop(&guests[i]); }
    inventory_charges(guests, count);
    if (gate >= 0) { (void)uos_nfd_close((unsigned)gate); }
    return status;
}

static int inventory_command(unsigned first, unsigned count)
{
    char action[16], name[128], source[128];
    if (count < 2 || count > 4 || uos_arg(first + 1, action, sizeof(action)) <= 0) { return 2; }
    if (count == 2 && !strcmp(action, "list")) { return inventory_list(NULL) ? 0 : 1; }
    if (!strcmp(action, "limits") && count <= 3) {
        if (count == 3 && uos_arg(first + 2, name, sizeof(name)) <= 0) { return 2; }
        int64_t gate = inventory_gate();
        bool ok = gate >= 0 && inventory_limits(count == 3 ? name : NULL);
        if (gate >= 0) { (void)uos_nfd_close((unsigned)gate); }
        return ok ? 0 : 1;
    }
    if (count < 3 || uos_arg(first + 2, name, sizeof(name)) <= 0 || !inventory_name(name)) { return 2; }
    if (count == 4 && uos_arg(first + 3, source, sizeof(source)) <= 0) { return 2; }
    if (!strcmp(action, "inspect") && count == 3) { return inventory_list(name) ? 0 : 1; }
    if (!strcmp(action, "start") && (count == 3 || inventory_name(source))) {
        return inventory_run(name, count == 4 ? source : NULL);
    }
    bool migration = !strcmp(action, "export") || !strcmp(action, "import");
    bool clone = !strcmp(action, "clone");
    if (!(count == 3 && !strcmp(action, "reclaim")) &&
        !(count == 4 && (migration || clone || !strcmp(action, "register") || !strcmp(action, "update")))) {
        return 2;
    }
    if (clone && (!inventory_name(source) || !strcmp(name, source))) { return 2; }
    int64_t gate = inventory_gate();
    bool ok = gate >= 0 &&
        (migration ? inventory_migrate(!strcmp(action, "import"), name, source)
                   : inventory_change(action, name, count == 4 ? source : NULL));
    if (gate >= 0) { (void)uos_nfd_close((unsigned)gate); }
    uos_puts(ok ? "Inventory change committed.\n" : "Inventory change refused.\n");
    return ok ? 0 : 1;
}

int app_main(void)
{
    char mode[20], path[128], disk[128], checkpoint[128], overlay[128];
    unsigned argc = uos_argc(), argi = 1;
    bool nat = false, limited = false;
    if (argc >= 2 && uos_arg(argi, mode, sizeof(mode)) > 0 && !strcmp(mode, "--nat")) {
        nat = true;
        ++argi;
    }
    if (argc > argi && uos_arg(argi, mode, sizeof(mode)) > 0 &&
        (!strcmp(mode, "--cpus") || !strncmp(mode, "--cpus=", 7))) {
        bool separate = mode[6] == 0;
        if ((separate && (argc < argi + 3 || uos_arg(argi + 1, mode, sizeof(mode)) <= 0)) ||
            !app_args_uint(separate ? mode : mode + 7, HV_MAX_VCPUS, &cpu_limit) || !cpu_limit) {
            goto usage;
        }
        argi += separate ? 2 : 1;
        limited = true;
    }
    if (argc > argi && uos_arg(argi, mode, sizeof(mode)) > 0 && !strcmp(mode, "--limits")) {
        if (limited || argc < argi + 5 || uos_arg(argi + 1, mode, sizeof(mode)) <= 0 ||
            !app_args_uint(mode, 16384, &page_limit) || !page_limit || uos_arg(argi + 2, mode, sizeof(mode)) <= 0 ||
            !app_args_uint(mode, HV_MAX_VCPUS, &cpu_limit) || !cpu_limit ||
            uos_arg(argi + 3, mode, sizeof(mode)) <= 0 || !app_args_uint(mode, 3, &device_limit) || !device_limit) {
            goto usage;
        }
        argi += 4;
        limited = true;
    }
    unsigned rem = argc >= argi ? argc - argi : 0;
    if (rem < 1 || rem > 5 || uos_arg(argi, mode, sizeof(mode)) <= 0 ||
        (limited && strcmp(mode, "boot") && strcmp(mode, "boot-overlay") && strcmp(mode, "kernel"))) {
        goto usage;
    }
    int64_t fd = uos_nfd_open("/dev/ourhv", UOS_READ | UOS_WRITE | UOS_CLOEXEC);
    if (fd < 0) {
        uos_puts("ourvm: EL2 device unavailable or access denied\n");
        return 1;
    }
    controller = (unsigned)fd;
    if (!nat && !limited && !strcmp(mode, "inventory")) {
        int result = uos_call2(UOS_SYS_VFS_CONTROL, UOS_VFS_UMASK, 077) < 0 ? 1 : inventory_command(argi, rem);
        (void)uos_nfd_close(controller);
        if (result == 2) { goto usage; }
        return result;
    }
    int status = 1;
    uint64_t vm = 0, sibling = 0;
    if (!nat && rem == 1 && !strcmp(mode, "check")) {
        status = check("/boot/HVGUEST.BIN");
    } else if (!nat && rem == 1 && !strcmp(mode, "groupcheck")) {
        status = check_group() ? 0 : 1;
    } else if (!nat && rem == 1 && !strcmp(mode, "smpcheck")) {
        status = check_smp("/boot/HVGUEST.BIN") ? 0 : 1;
        if (!status) { uos_puts("PASS: OurHV concurrent secondary core SMP execution.\n"); }
    } else if (!nat && rem == 1 && !strcmp(mode, "linkcheck")) {
        status = check_link("/boot/HVGUEST.BIN") ? 0 : 1;
        if (!status) { uos_puts("PASS: OurHV switched Ethernet frames between two guests.\n"); }
    } else if (!nat && rem == 1 && !strcmp(mode, "natpeercheck")) {
        status = check_nat_peer("/boot/HVGUEST.BIN") ? 0 : 1;
        if (!status) { uos_puts("PASS: OurHV routed guest-to-guest NAT frames cleanly.\n"); }
    } else if (!nat && (rem == 1 || rem == 2) && !strcmp(mode, "netcheck")) {
        bool testing_checkpoint = rem == 2 && uos_arg(argi + 1, path, sizeof(path)) > 0;
        status =
            (rem == 1 || testing_checkpoint) && check_network("/boot/HVGUEST.BIN", testing_checkpoint ? path : NULL)
            ? 0
            : 1;
        if (!status) {
            uos_puts("PASS: OurHV VirtIO-net framed RX, TX and vGIC completion.\n");
            if (testing_checkpoint) { uos_puts("PASS: OurHV restored partially transferred RX and TX frames.\n"); }
        }
    } else if (!nat && rem == 4 && !strcmp(mode, "natcheck") && uos_arg(argi + 1, path, sizeof(path)) > 0 &&
               uos_arg(argi + 2, disk, sizeof(disk)) > 0 && uos_arg(argi + 3, checkpoint, sizeof(checkpoint)) > 0) {
        status = check_nat("/boot/HVGUEST.BIN", path, disk, checkpoint) ? 0 : 1;
        if (!status) { uos_puts("PASS: OurHV uplink NAT served guest DHCP, ICMP, UDP and TCP.\n"); }
    } else if (rem >= 2 && uos_arg(argi + 1, path, sizeof(path)) > 0) {
        if (!nat && !strcmp(mode, "group") && rem == 5) {
            unsigned first, second;
            if (uos_arg(argi + 2, overlay, sizeof(overlay)) <= 0 ||
                !app_args_uint(overlay, HV_GROUP_MAX_WEIGHT, &first) || !first ||
                uos_arg(argi + 3, disk, sizeof(disk)) <= 0 || uos_arg(argi + 4, overlay, sizeof(overlay)) <= 0 ||
                !app_args_uint(overlay, HV_GROUP_MAX_WEIGHT, &second) || !second) {
                goto done;
            }
            vm = launch_profile(path);
            sibling = vm ? launch_profile(disk) : 0;
            if (vm && sibling && !simple(HV_GROUP_JOIN, vm, first, 0, 0) &&
                !simple(HV_GROUP_JOIN, sibling, second, 0, 0)) {
                group_console = true;
                status = interact(vm, NULL, false);
                group_console = false;
                struct uos_hv_call a = {.op = HV_GROUP_INFO, .handle = vm},
                                   b = {.op = HV_GROUP_INFO, .handle = sibling};
                if (!invoke(&a) && !invoke(&b)) {
                    printf(
                        "ourvm: group granted %llu and %llu usec\n", (unsigned long long)a.b, (unsigned long long)b.b);
                }
            } else {
                uos_puts("ourvm: group refused before guest execution\n");
            }
        } else if (!nat && !strcmp(mode, "profile") && (rem == 2 || rem == 3)) {
            if (rem == 3 && uos_arg(argi + 2, checkpoint, sizeof(checkpoint)) <= 0) { goto done; }
            vm = launch_profile(path);
            if (vm) {
                status = interact(vm, rem == 3 ? checkpoint : NULL, true);
            } else {
                uos_puts("ourvm: profile refused before guest execution\n");
            }
        } else if (!nat && rem == 2 && !strcmp(mode, "portable")) {
            if (path_call(HV_LOAD_PORTABLE, 0, path, &vm)) { status = interact(vm, NULL, true); }
        } else if (!nat && rem == 5 && !strcmp(mode, "export") &&
                   uos_arg(argi + 2, checkpoint, sizeof(checkpoint)) > 0 && uos_arg(argi + 3, disk, sizeof(disk)) > 0 &&
                   uos_arg(argi + 4, overlay, sizeof(overlay)) > 0) {
            status = export_bundle(path, checkpoint, disk, overlay) ? 0 : 1;
            uos_puts(status ? "ourvm: bundle export failed\n" : "ourvm: portable bundle exported\n");
        } else if (!nat && rem == 2 && !strcmp(mode, "inspect")) {
            status = checkpoint_info(path) ? 0 : 1;
        } else if (!nat && rem == 2 && !strcmp(mode, "envelopecheck")) {
            status = envelope_check(path) ? 0 : 1;
            if (!status) { uos_puts("PASS: OurHV resource envelopes and 20 guest teardown cycles.\n"); }
        } else if (!nat && rem == 2 && !strcmp(mode, "overlaycheck")) {
            status = overlay_check(path) ? 0 : 1;
            if (!status) { uos_puts("PASS: shared base and isolated overlays.\n"); }
        } else if (!nat && !strcmp(mode, "boot-overlay") && (rem == 4 || rem == 5)) {
            vm = new_guest();
            if (vm && uos_arg(argi + 2, disk, sizeof(disk)) > 0 && uos_arg(argi + 3, overlay, sizeof(overlay)) > 0 &&
                attach_overlay(vm, disk, overlay) && launch(vm, path, 0) &&
                (rem == 4 || uos_arg(argi + 4, checkpoint, sizeof(checkpoint)) > 0)) {
                status = interact(vm, rem == 5 ? checkpoint : NULL, false);
            }
        } else if (!nat && !strcmp(mode, "kernelcheck") && rem <= 3) {
            if (rem == 3 && uos_arg(argi + 2, disk, sizeof(disk)) <= 0) { goto done; }
            status = check_kernel(path, rem == 3 ? disk : NULL) ? 0 : 1;
            if (!status) {
                if (rem == 3) {
                    uos_puts("PASS: OurHV nested EL0 ran HELLO.ELF and read its own /data.\n");
                } else {
                    uos_puts(
                        "PASS: OurHV booted the unmodified OurOS kernel ELF and executed an interactive monitor command.\n");
                }
            }
        } else if (!strcmp(mode, "kernel") && rem <= 3) {
            vm = new_guest();
            if (vm && (!nat || !simple(HV_NET_ENABLE, vm, 2, 0, 0)) &&
                (rem == 2 || (uos_arg(argi + 2, disk, sizeof(disk)) > 0 && path_call(HV_DISK, vm, disk, NULL))) &&
                load_kernel_file(vm, path)) {
                status = interact(vm, NULL, false);
            }
        } else if (!nat && !strcmp(mode, "load") && rem == 2) {
            if (path_call(HV_LOAD, 0, path, &vm)) { status = interact(vm, NULL, true); }
        } else if (!strcmp(mode, "boot") && rem <= 4) {
            vm = new_guest();
            if (vm && (!nat || !simple(HV_NET_ENABLE, vm, 2, 0, 0)) && launch(vm, path, 0) &&
                (rem == 2 || (uos_arg(argi + 2, disk, sizeof(disk)) > 0 && path_call(HV_DISK, vm, disk, NULL))) &&
                (rem < 4 || uos_arg(argi + 3, checkpoint, sizeof(checkpoint)) > 0)) {
                status = interact(vm, rem == 4 ? checkpoint : NULL, false);
            }
        }
    }
done:
    if (sibling) { (void)simple(HV_DESTROY, sibling, 0, 0, 0); }
    if (vm) { (void)simple(HV_DESTROY, vm, 0, 0, 0); }
    (void)uos_nfd_close(controller);
    return status;
usage:
    uos_puts(
        "Usage: ourvm [--nat] check | smpcheck | linkcheck | natpeercheck | netcheck [/data/CP] | natcheck IP UDP TCP | kernelcheck KERNEL.ELF [DISK] | kernel KERNEL.ELF [DISK] | boot GUEST.BIN [/data/DISK [/data/CP]] | load /data/CP\n");
    uos_puts("       ourvm inspect CHECKPOINT | boot-overlay GUEST.BIN BASE OVERLAY [CHECKPOINT]\n");
    uos_puts("       ourvm [--nat] --cpus COUNT boot GUEST.BIN [DISK [CHECKPOINT]]\n");
    uos_puts("       ourvm profile /PATH [CHECKPOINT] | portable /data/DIRECTORY | groupcheck\n");
    uos_puts("       ourvm group FIRST WEIGHT SECOND WEIGHT\n");
    uos_puts("       ourvm export DESTINATION CHECKPOINT BASE OVERLAY\n");
    uos_puts("       ourvm inventory list | inspect NAME | register NAME PROFILE | update NAME PROFILE\n");
    uos_puts("       ourvm inventory clone DESTINATION SOURCE | start NAME [NAME] | reclaim NAME\n");
    uos_puts(
        "       ourvm inventory limits [\"GUESTS PAGES CPUS DEVICES\"] | export NAME DIRECTORY | import NAME DIRECTORY\n");
    uos_puts("       Add --limits PAGES VCPUS DEVICES before boot, boot-overlay or kernel.\n");
    return 2;
}
