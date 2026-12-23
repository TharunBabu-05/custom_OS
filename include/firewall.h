#ifndef OUROS_FIREWALL_H
#define OUROS_FIREWALL_H
#include "user_abi.h"
#include <stdbool.h>
#include <stddef.h>
struct firewall_packet {
    const uint8_t *source, *target;
    uint8_t family, protocol, flags;
    uint16_t source_port, target_port;
};
struct firewall_config {
    uint8_t version, count, allow_in, allow_out, stateful, reserved[3];
    struct uos_firewall_rule rules[UOS_FW_MAX];
};
void firewall_export(struct firewall_config *);
bool firewall_import(const struct firewall_config *);
void firewall_load_saved(void);
bool firewall_config_command(const char *);
bool firewall_add(const struct uos_firewall_rule *);
bool firewall_remove(unsigned);
bool firewall_get(unsigned, struct uos_firewall_rule *);
bool firewall_policy(unsigned direction, bool allow);
void firewall_profile(bool enabled);
void firewall_clear(void);
void firewall_info(struct uos_firewall_info *);
bool firewall_check(unsigned direction, const struct firewall_packet *, uint64_t now, bool record);
bool firewall_frame(unsigned direction, const void *, size_t, uint64_t now);
bool firewall_frame_on(unsigned interface, unsigned direction, const void *, size_t, uint64_t now);
/* A successful result borrows a frame until the next ingress call. */
bool firewall_ingress(unsigned interface, const uint8_t **frame, size_t *bytes, uint64_t now);
#endif
