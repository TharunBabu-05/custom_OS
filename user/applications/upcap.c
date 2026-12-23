#include "native_dev.h"
#include "probe_vm.h"
#include <stdlib.h>
#include <string.h>

static int64_t capture(unsigned operation, void *buffer, size_t bytes)
{ return uos_call4(UOS_SYS_CAPTURE, operation, (uintptr_t)buffer, bytes, 0); }

static bool output(uint64_t file, const void *record, size_t bytes)
{ return uos_write_file(file, record, bytes) == (int64_t)bytes; }

static size_t port_filter(const char *option, struct probe_instruction *code)
{
    unsigned protocol = !strncmp(option, "tcp:", 4) ? 6 : !strncmp(option, "udp:", 4) ? 17 : 0;
    unsigned port;
    if (!protocol || !app_args_uint(option + 4, 65535, &port) || !port) { return 0; }
    const struct probe_instruction program[] = {
        {PROBE_CONTEXT, 0, 0, 0, PROBE_PROTOCOL},
        {PROBE_EQ, 0, 0, 0, protocol},
        {PROBE_JZ, 0, 0, 0, 9},
        {PROBE_CONTEXT, 0, 0, 0, PROBE_SOURCE_PORT},
        {PROBE_EQ, 0, 0, 0, port},
        {PROBE_CONTEXT, 1, 0, 0, PROBE_TARGET_PORT},
        {PROBE_EQ, 1, 0, 0, port},
        {PROBE_ADD, 0, 1, 0, 0},
        {PROBE_COUNT, 0, 0, 0, 0},
        {PROBE_EXIT, 0, 0, 0, 0}};
    memcpy(code, program, sizeof(program));
    return sizeof(program);
}
static bool ng_header(uint64_t file)
{
    const uint32_t section[] = {0x0a0d0d0a, 28, 0x1a2b3c4d, 1, UINT32_MAX, UINT32_MAX, 28};
    const uint32_t interface[] = {1, 20, 1, UOS_CAPTURE_SNAP, 20};
    return output(file, section, sizeof(section)) && output(file, interface, sizeof(interface));
}
static bool ng_packet(uint64_t file, const struct uos_capture_record *packet, uint64_t timestamp)
{
    uint32_t row[8 + UOS_CAPTURE_SNAP / 4] = {0};
    size_t padded = (packet->captured + 3u) & ~3u;
    uint32_t total = (uint32_t)(32 + padded);
    row[0] = 6;
    row[1] = total;
    row[3] = (uint32_t)(timestamp >> 32);
    row[4] = (uint32_t)timestamp;
    row[5] = packet->captured;
    row[6] = packet->original;
    memcpy(row + 7, packet->frame, packet->captured);
    row[7 + padded / 4] = total;
    return output(file, row, total);
}
int app_main(void)
{
    char path[DEV_PATH], option[DEV_PATH], seconds[12];
    unsigned duration = 10;
    int64_t argc = uos_argc();
    if (argc < 2 || argc > 4 || uos_arg(1, path, sizeof(path)) <= 0 ||
        (argc >= 3 &&
         (uos_arg(2, seconds, sizeof(seconds)) <= 0 || !app_args_uint(seconds, 120, &duration) || !duration)) ||
        (argc == 4 && uos_arg(3, option, sizeof(option)) <= 0)) {
        uos_puts(
            "Usage: upcap OUTPUT.pcap|OUTPUT.pcapng [SECONDS [ip|ipv6|arp|tcp:PORT|udp:PORT|if:NUMBER|FILTER.BIN]]\n");
        return 2;
    }
    struct probe_instruction code[PROBE_INSNS];
    size_t filter_bytes = 0;
    if (argc == 4) {
        unsigned type = !strcmp(option, "ip") ? 0x0800
            : !strcmp(option, "ipv6")         ? 0x86dd
            : !strcmp(option, "arp")          ? 0x0806
                                              : 0;
        if (type) {
            const struct probe_instruction program[] = {
                {PROBE_CONTEXT, 0, 0, 0, PROBE_CODE},
                {PROBE_EQ, 0, 0, 0, type},
                {PROBE_COUNT, 0, 0, 0, 0},
                {PROBE_EXIT, 0, 0, 0, 0}};
            memcpy(code, program, sizeof(program));
            filter_bytes = sizeof(program);
        } else if (!strncmp(option, "if:", 3)) {
            unsigned interface;
            if (!app_args_uint(option + 3, UOS_FW_QEMU_SECONDARY, &interface)) { return 2; }
            const struct probe_instruction program[] = {
                {PROBE_CONTEXT, 0, 0, 0, PROBE_INTERFACE},
                {PROBE_EQ, 0, 0, 0, interface},
                {PROBE_COUNT, 0, 0, 0, 0},
                {PROBE_EXIT, 0, 0, 0, 0}};
            memcpy(code, program, sizeof(program));
            filter_bytes = sizeof(program);
        } else if (!strncmp(option, "tcp:", 4) || !strncmp(option, "udp:", 4)) {
            filter_bytes = port_filter(option, code);
            if (!filter_bytes) { return 2; }
        } else if (!dev_read(option, code, sizeof(code), &filter_bytes) || !filter_bytes) {
            uos_puts("upcap: cannot read filter\n");
            return 2;
        }
    }
    int64_t status = capture(UOS_CAPTURE_START, code, filter_bytes);
    if (status) {
        printf("upcap: capture unavailable (%lld)\n", (long long)status);
        return 1;
    }
    int64_t file = uos_open(path, UOS_WRITE | UOS_CREATE | UOS_EXCL);
    if (file < 0) {
        (void)capture(UOS_CAPTURE_STOP, NULL, 0);
        uos_puts("upcap: cannot create output\n");
        return 1;
    }
    const struct {
        uint32_t magic;
        uint16_t major, minor;
        uint32_t zone, accuracy, snap, link;
    } header = {0xa1b2c3d4, 2, 4, 0, 0, UOS_CAPTURE_SNAP, 1};
    uint64_t began = (uint64_t)uos_time_us();
    struct uos_utc_time utc;
    bool wall_time = uos_utc_time(&utc) == 0;
    uint64_t epoch = wall_time ? utc.unix_seconds : 0;
    size_t path_bytes = uos_length(path);
    bool pcapng = path_bytes >= 7 && !strcmp(path + path_bytes - 7, ".pcapng");
    bool good = pcapng ? ng_header((uint64_t)file) : output((uint64_t)file, &header, sizeof(header));
    unsigned records = 0;
    printf("upcap: capturing Ethernet (%s timestamps)\n", wall_time ? "UTC" : "boot-relative");
    while (good && (uint64_t)uos_time_us() - began < (uint64_t)duration * 1000000) {
        struct uos_capture_record packet;
        status = capture(UOS_CAPTURE_READ, &packet, sizeof(packet));
        if (status == UOS_EAGAIN) {
            if (uos_sleep_ms(10)) { break; }
            continue;
        }
        if (status || packet.captured > sizeof(packet.frame) || packet.captured > packet.original) {
            good = false;
            break;
        }
        uint64_t t = wall_time ? (packet.time_us >= began ? packet.time_us - began : 0) : packet.time_us;
        struct {
            uint32_t seconds, microseconds, captured, original;
            uint8_t data[UOS_CAPTURE_SNAP];
        } row = {
            .seconds = (uint32_t)(epoch + t / 1000000),
            .microseconds = (uint32_t)(t % 1000000),
            .captured = packet.captured,
            .original = packet.original};
        memcpy(row.data, packet.frame, packet.captured);
        good = pcapng ? ng_packet((uint64_t)file, &packet, epoch * 1000000 + t)
                      : output((uint64_t)file, &row, 16 + packet.captured);
        records += good;
    }
    int64_t dropped = capture(UOS_CAPTURE_STOP, NULL, 0);
    int64_t closed = uos_close((uint64_t)file);
    if (!good || closed || dropped < 0) {
        (void)uos_remove(path, 0);
        uos_puts("upcap: capture or output failed\n");
        return 1;
    }
    printf("upcap: saved %u packets, queue drops=%lld\n", records, (long long)dropped);
    return 0;
}
