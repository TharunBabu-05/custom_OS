#include "ipv6.h"
#include "stdio.h"
#include "text_io.h"
#include <string.h>

static int64_t control(unsigned op, uint64_t a, uint64_t b) { return uos_call(UOS_SYS_FIREWALL, op, a, b, 0, 0, 0); }

static unsigned direction(const char *s)
{ return text_equal(s, "in") ? UOS_FW_IN : text_equal(s, "out") ? UOS_FW_OUT : 0; }

static const char *const interfaces[] = {"any", "qemu", "eth", "wifi", "tunnel", "primary", "secondary"};

static bool interface(const char *s, uint8_t *value)
{
    for (unsigned i = 0; i < sizeof(interfaces) / sizeof(*interfaces); ++i) {
        if (text_equal(s, interfaces[i])) {
            *value = (uint8_t)i;
            return true;
        }
    }
    return false;
}

static int64_t service(bool override_port)
{
    static const struct {
        const char *name;
        uint16_t port;
        uint8_t protocol;
    } services[] = {{"ssh", 22, 6},  {"http", 80, 6},    {"https", 443, 6},
                    {"dns", 53, 17}, {"dns-tcp", 53, 6}, {"ntp", 123, 17}};
    struct uos_firewall_rule r = {.allow = 1};
    char s[16];
    if (uos_arg(2, s, sizeof(s)) <= 0 || !interface(s, &r.interface) || uos_arg(3, s, sizeof(s)) <= 0 ||
        !(r.direction = (uint8_t)direction(s)) || uos_arg(4, s, sizeof(s)) <= 0 || (s[0] != '4' && s[0] != '6') ||
        s[1]) {
        return UOS_ERROR;
    }
    r.family = (uint8_t)(s[0] - '0');
    if (uos_arg(5, s, sizeof(s)) <= 0) { return UOS_ERROR; }
    for (unsigned i = 0; i < sizeof(services) / sizeof(*services); ++i) {
        if (text_equal(s, services[i].name)) {
            r.target_port = services[i].port;
            r.protocol = services[i].protocol;
            break;
        }
    }
    if (!r.protocol) { return UOS_ERROR; }
    if (override_port) {
        unsigned port;
        if (uos_arg(6, s, sizeof(s)) <= 0 || !text_count(s, 65535, &port) || !port) { return UOS_ERROR; }
        r.target_port = (uint16_t)port;
    }
    return control(UOS_FW_ADD, (uintptr_t)&r, 0);
}

static bool ipv4(char *s, uint8_t address[4])
{
    for (unsigned i = 0; i < 4; ++i) {
        char *end = s;
        while (*end && *end != '.') { ++end; }
        if ((*end != 0) != (i < 3)) { return false; }
        *end = 0;
        unsigned part;
        if (!text_count(s, 255, &part)) { return false; }
        address[i] = (uint8_t)part;
        s = end + 1;
    }
    return true;
}

static bool cidr(char *s, unsigned family, uint8_t *address, uint8_t *prefix)
{
    if (text_equal(s, "any")) { return true; }
    unsigned bits = family == 4 ? 32 : 128;
    char *end = s;
    while (*end && *end != '/') { ++end; }
    if (*end) {
        *end = 0;
        if (!text_count(end + 1, bits, &bits)) { return false; }
    }
    *prefix = (uint8_t)bits;
    return family == 4 ? ipv4(s, address) : ipv6_parse(s, address);
}

static int64_t add(void)
{
    char s[64];
    struct uos_firewall_rule r = {0};
    unsigned n;
    if (uos_arg(2, s, sizeof(s)) <= 0 || !(r.direction = (uint8_t)direction(s)) || uos_arg(3, s, sizeof(s)) <= 0 ||
        (!text_equal(s, "allow") && !text_equal(s, "drop"))) {
        return UOS_ERROR;
    }
    r.allow = text_equal(s, "allow");
    int64_t length = uos_arg(4, s, sizeof(s));
    if (length < 2 || (s[length - 1] != '4' && s[length - 1] != '6')) { return UOS_ERROR; }
    r.family = (uint8_t)(s[length - 1] - '0');
    s[length - 1] = 0;
    if (text_equal(s, "tcp")) {
        r.protocol = 6;
    } else if (text_equal(s, "udp")) {
        r.protocol = 17;
    } else if (text_equal(s, "icmp")) {
        r.protocol = r.family == 4 ? 1 : 58;
    } else if (!text_equal(s, "any")) {
        return UOS_ERROR;
    }
    if (uos_arg(5, s, sizeof(s)) <= 0 || !cidr(s, r.family, r.source, &r.source_prefix) ||
        uos_arg(6, s, sizeof(s)) <= 0 || !cidr(s, r.family, r.target, &r.target_prefix) ||
        uos_arg(7, s, sizeof(s)) <= 0) {
        return UOS_ERROR;
    }
    char *ports = strchr(s, ',');
    if (!ports) { return UOS_ERROR; }
    *ports++ = 0;
    char *state = strchr(ports, ',');
    if (!state) { return UOS_ERROR; }
    *state++ = 0;
    if (!text_count(s, 65535, &n)) { return UOS_ERROR; }
    r.source_port = (uint16_t)n;
    if (!text_count(ports, 65535, &n)) { return UOS_ERROR; }
    r.target_port = (uint16_t)n;
    if (text_equal(state, "new")) {
        r.state = UOS_FW_NEW;
    } else if (text_equal(state, "established")) {
        r.state = UOS_FW_ESTABLISHED;
    } else if (!text_equal(state, "any")) {
        return UOS_ERROR;
    }
    return control(UOS_FW_ADD, (uintptr_t)&r, 0);
}

static void print_cidr(const uint8_t *address, unsigned family, unsigned bits)
{
    if (family == 4) {
        printf("%u.%u.%u.%u/%u", address[0], address[1], address[2], address[3], bits);
        return;
    }
    for (unsigned i = 0; i < 16; i += 2) { printf("%s%x", i ? ":" : "", (unsigned)address[i] * 256 + address[i + 1]); }
    printf("/%u", bits);
}

static int64_t list(void)
{
    struct uos_firewall_info info;
    int64_t result = control(UOS_FW_INFO, (uintptr_t)&info, 0);
    if (result) { return result; }
    printf("Firewall rules=%u flows=%u\n", info.rules, info.flows);
    for (unsigned i = 0; i < 2; ++i) {
        printf(
            "%s policy=%s allowed=%llu dropped=%llu\n", i ? "out" : "in", info.default_allow[i] ? "allow" : "drop",
            (unsigned long long)info.allowed[i], (unsigned long long)info.dropped[i]);
    }
    for (unsigned i = 1; i <= info.rules; ++i) {
        struct uos_firewall_rule r;
        if (control(UOS_FW_GET, i, (uintptr_t)&r)) { break; }
        printf(
            "%u %s %s IPv%u proto=%u iface=%s ", i, r.direction == UOS_FW_IN ? "in" : "out", r.allow ? "allow" : "drop",
            r.family, r.protocol, interfaces[r.interface]);
        print_cidr(r.source, r.family, r.source_prefix);
        printf(" -> ");
        print_cidr(r.target, r.family, r.target_prefix);
        printf(
            " ports=%u,%u state=%s\n", r.source_port, r.target_port,
            r.state == UOS_FW_NEW               ? "new"
                : r.state == UOS_FW_ESTABLISHED ? "established"
                                                : "any");
    }
    return 0;
}

int app_main(void)
{
    int64_t argc = uos_argc(), result = UOS_ERROR;
    char cmd[16], arg[16];
    unsigned n;
    if (argc == 1 || (argc == 2 && uos_arg(1, cmd, sizeof(cmd)) > 0 && text_equal(cmd, "list"))) {
        result = list();
    } else if (uos_arg(1, cmd, sizeof(cmd)) > 0) {
        if (argc == 8 && text_equal(cmd, "add")) {
            result = add();
        } else if ((argc == 6 || argc == 7) && text_equal(cmd, "service")) {
            result = service(argc == 7);
        } else if (argc == 3 && text_equal(cmd, "profile") && uos_arg(2, arg, sizeof(arg)) > 0 &&
                   (text_equal(arg, "deny") || text_equal(arg, "open"))) {
            result = control(UOS_FW_PROFILE, text_equal(arg, "deny"), 0);
        } else if (argc == 2 && text_equal(cmd, "clear")) {
            result = control(UOS_FW_CLEAR, 0, 0);
        } else if (argc == 3 && text_equal(cmd, "delete") && uos_arg(2, arg, sizeof(arg)) > 0 &&
                   text_count(arg, UOS_FW_MAX, &n)) {
            result = control(UOS_FW_REMOVE, n, 0);
        } else if (argc == 4 && text_equal(cmd, "policy") && uos_arg(2, arg, sizeof(arg)) > 0 && (n = direction(arg)) &&
                   uos_arg(3, arg, sizeof(arg)) > 0 && (text_equal(arg, "allow") || text_equal(arg, "drop"))) {
            result = control(UOS_FW_POLICY, n, text_equal(arg, "allow"));
        }
    }
    if (result == UOS_EACCES) {
        uos_puts("fw: administrator and network permissions required\n");
    } else if (result) {
        uos_puts(
            "Usage: fw list | clear | delete INDEX | policy in|out allow|drop\n"
            "       fw profile deny|open\n"
            "       fw service any|qemu|eth|wifi|tunnel|primary|secondary in|out 4|6 ssh|http|https|dns|dns-tcp|ntp [PORT]\n"
            "       fw add in allow tcp4 SRC DST SPORT,DPORT,established\n"
            "       Protocols: any/tcp/udp/icmp followed by family 4 or 6. States: any/new/established.\n"
            "       Use any for an unrestricted CIDR and 0 for an unrestricted port.\n");
    }
    return result != 0;
}
