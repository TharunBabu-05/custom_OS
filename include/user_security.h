#ifndef OUROS_USER_SECURITY_H
#define OUROS_USER_SECURITY_H
#include <stdint.h>

enum {
    UOS_ATTEST_QUOTE = 1,
    UOS_ATTEST_EVENT,
    UOS_MEASURE_TEXT = 1,
    UOS_MEASURE_RODATA,
    UOS_MEASURE_DATA,
    UOS_MEASURE_DTB,
    UOS_MEASURE_BOOTARGS,
    UOS_MEASURE_EXEC_POLICY,
    UOS_MEASURE_BOOT_CONFIG,
    UOS_MEASURE_ELF,
    UOS_MEASURE_SIGNED = 1,
    UOS_ATTEST_ENFORCING = 1
};
struct uos_measurement {
    uint64_t sequence;
    uint32_t kind, flags;
    char label[64];
    unsigned char digest[32], chain[32];
};
struct uos_attestation {
    uint64_t first, count;
    uint32_t version, flags;
    unsigned char boot[32], base[32], tip[32], binding[32];
};
/* QUOTE receives a 32-byte caller nonce and returns the current snapshot.
 * EVENT takes a one-based sequence and returns a measurement. */

enum {
    UOS_KEY_IMPORT = 1,
    UOS_KEY_GENERATE,
    UOS_KEY_FIND,
    UOS_KEY_PUBLIC,
    UOS_KEY_SIGN,
    UOS_KEY_MAC,
    UOS_KEY_REVOKE,
    UOS_KEY_HMAC = 1,
    UOS_KEY_P256,
    UOS_KEY_PROCESS = 1,
    UOS_KEY_UID,
    UOS_KEY_NAME = 24,
    UOS_KEY_BYTES = 32,
    UOS_KEY_MESSAGE_MAX = 4096
};
struct uos_key_spec {
    uint32_t type, scope;
    char name[UOS_KEY_NAME];
    unsigned char secret[UOS_KEY_BYTES];
};

enum {
    UOS_AUDIT_STATUS = 1,
    UOS_AUDIT_VERIFY,
    UOS_AUDIT_READ,
    UOS_AUDIT_FLUSH,
    UOS_AUDIT_LOGIN = 1,
    UOS_AUDIT_FILTER,
    UOS_AUDIT_CAPABILITY,
    UOS_AUDIT_FIREWALL,
    UOS_AUDIT_SIGNATURE,
    UOS_AUDIT_LOST,
    UOS_AUDIT_BOOT,
    UOS_AUDIT_SERVICE,
    UOS_AUDIT_TRUST_ROTATION,
    UOS_AUDIT_ACCOUNT,
    UOS_AUDIT_UNVEIL, /* task 577: argument is the refused rights */
    UOS_AUDIT_ALERT /* task 597: argument is the rule | detail << 8 */
};
struct uos_audit_record {
    uint64_t sequence, ticks, pid, count, argument;
    uint32_t uid, kind;
    unsigned char chain[32];
};
struct uos_audit_status {
    uint64_t records, pending, lost, counter_hz;
    uint32_t version, state;
    unsigned char tip[32];
};
enum { UOS_AUDIT_WAITING = 0, UOS_AUDIT_ACTIVE, UOS_AUDIT_INVALID, UOS_AUDIT_FULL, UOS_AUDIT_MEDIA_ERROR };
#endif
