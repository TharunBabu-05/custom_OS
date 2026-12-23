#ifndef OUROS_SDK_CAPS_H
#define OUROS_SDK_CAPS_H
#include "package_format.h"
#include "sdk_version.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    SDK_CAPS_SCHEMA = 1,
    SDK_CAPS_TEXT_MAX = 256,
    SDK_COMPAT_MAX = 255,
    SDK_FEATURES_MAX = 192,
    SDK_REASON_MAX = 96
};

struct sdk_abi_info {
    uint32_t sdk_version;
    uint32_t syscall_abi;
    unsigned arch;
    char features[SDK_FEATURES_MAX];
    uint32_t syscall_abi_minor;
};

#define SDK_PORTABLE_FEATURES "native,positioned_io,file_locks,wasm,posix_core,abi_v1_1"
#define SDK_AARCH64_FEATURES SDK_PORTABLE_FEATURES ",posix,packages,services,shared_libc,tls13,gui,canvas"

static inline void sdk_caps_copy(char *dst, size_t cap, const char *src)
{
    if (!cap) { return; }
    size_t i = 0;
    while (i + 1 < cap && src[i]) {
        dst[i] = src[i];
        ++i;
    }
    dst[i] = 0;
}

static inline char *sdk_caps_append(char *dst, char *end, const char *src)
{
    while (dst + 1 < end && *src) { *dst++ = *src++; }
    *dst = 0;
    return dst;
}

static inline char *sdk_caps_append_u32(char *dst, char *end, uint32_t value)
{
    char digits[10];
    unsigned n = 0;
    do {
        digits[n++] = (char)('0' + value % 10);
        value /= 10;
    } while (value);
    while (n && dst + 1 < end) { *dst++ = digits[--n]; }
    *dst = 0;
    return dst;
}

static inline bool sdk_caps_eq(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

static inline bool sdk_caps_parse_u32_any(const char *text, size_t len, uint32_t *out)
{
    if (!len || !out) { return false; }
    uint64_t value = 0;
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)text[i];
        if (c < '0' || c > '9') { return false; }
        value = value * 10 + (unsigned)(c - '0');
        if (value > UINT32_MAX) { return false; }
    }
    *out = (uint32_t)value;
    return true;
}

static inline bool sdk_caps_parse_u32(const char *text, size_t len, uint32_t *out)
{ return sdk_caps_parse_u32_any(text, len, out) && *out != 0; }

static inline bool sdk_caps_token_valid(const char *text, size_t len)
{
    if (!len) { return false; }
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)text[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || (i && c == '_');
        if (!ok) { return false; }
    }
    return true;
}

static inline void sdk_abi_default(struct sdk_abi_info *out)
{
    out->sdk_version = OUROS_SDK_VERSION;
    out->syscall_abi = OUROS_SYSCALL_ABI_VERSION;
    out->syscall_abi_minor = OUROS_SYSCALL_ABI_MINOR;
    out->arch = package_host_arch();
#if defined(__aarch64__)
    sdk_caps_copy(out->features, sizeof(out->features), SDK_AARCH64_FEATURES);
#else
    sdk_caps_copy(out->features, sizeof(out->features), SDK_PORTABLE_FEATURES);
#endif
}

/* Shared kernel report formatter. The probe reports the running kernel's
 * architecture, ABI revision and available filesystem capability. */
static inline size_t sdk_abi_report(char text[SDK_CAPS_TEXT_MAX], bool v7)
{
    struct sdk_abi_info info;
    sdk_abi_default(&info);
    char *p = text, *end = text + SDK_CAPS_TEXT_MAX;
    p = sdk_caps_append(p, end, "sdk_version=");
    p = sdk_caps_append_u32(p, end, info.sdk_version);
    p = sdk_caps_append(p, end, "\nsyscall_abi=");
    p = sdk_caps_append_u32(p, end, info.syscall_abi);
    p = sdk_caps_append(p, end, "\nsyscall_abi_minor=");
    p = sdk_caps_append_u32(p, end, info.syscall_abi_minor);
    p = sdk_caps_append(p, end, "\narch=");
    p = sdk_caps_append(p, end, package_arch_name(info.arch));
    p = sdk_caps_append(p, end, "\nfeatures=");
    p = sdk_caps_append(p, end, info.features);
    if (v7) { p = sdk_caps_append(p, end, ",v7"); }
    p = sdk_caps_append(p, end, "\n");
    return (size_t)(p - text);
}

static inline bool sdk_abi_has(const struct sdk_abi_info *info, const char *feature)
{
    if (!info || !feature || !*feature) { return false; }
    size_t flen = 0;
    while (feature[flen]) { ++flen; }
    const char *p = info->features;
    while (*p) {
        const char *start = p;
        while (*p && *p != ',') { ++p; }
        size_t len = (size_t)(p - start);
        if (len == flen) {
            bool same = true;
            for (size_t i = 0; i < len; ++i) {
                if (start[i] != feature[i]) {
                    same = false;
                    break;
                }
            }
            if (same) { return true; }
        }
        if (*p == ',') { ++p; }
    }
    return false;
}

static inline bool sdk_abi_parse(const char *text, size_t bytes, struct sdk_abi_info *out)
{
    if (!text || !bytes || bytes > SDK_CAPS_TEXT_MAX || !out) { return false; }
    struct sdk_abi_info parsed = {0};
    bool has_sdk = false, has_abi = false, has_minor = false, has_arch = false, has_features = false;
    size_t at = 0;
    while (at < bytes) {
        size_t end = at;
        while (end < bytes && text[end] != '\n') { ++end; }
        size_t len = end - at;
        if (len && text[at + len - 1] == '\r') { --len; }
        if (len) {
            size_t eq = 0;
            while (eq < len && text[at + eq] != '=') { ++eq; }
            if (!eq || eq == len) { return false; }
            const char *k = text + at, *v = text + at + eq + 1;
            size_t vlen = len - eq - 1;
            char key[20];
            if (eq >= sizeof(key)) { return false; }
            for (size_t i = 0; i < eq; ++i) { key[i] = k[i]; }
            key[eq] = 0;
            if (sdk_caps_eq(key, "sdk_version")) {
                if (has_sdk || !sdk_caps_parse_u32(v, vlen, &parsed.sdk_version)) { return false; }
                has_sdk = true;
            } else if (sdk_caps_eq(key, "syscall_abi")) {
                if (has_abi || !sdk_caps_parse_u32(v, vlen, &parsed.syscall_abi)) { return false; }
                has_abi = true;
            } else if (sdk_caps_eq(key, "syscall_abi_minor")) {
                if (has_minor || !vlen ||
                    (!(vlen == 1 && *v == '0') && !sdk_caps_parse_u32(v, vlen, &parsed.syscall_abi_minor))) {
                    return false;
                }
                has_minor = true;
            } else if (sdk_caps_eq(key, "arch")) {
                char name[16];
                if (has_arch || !vlen || vlen >= sizeof(name)) { return false; }
                for (size_t i = 0; i < vlen; ++i) { name[i] = v[i]; }
                name[vlen] = 0;
                if (!package_arch_parse(name, &parsed.arch)) { return false; }
                has_arch = true;
            } else if (sdk_caps_eq(key, "features")) {
                if (has_features || vlen >= sizeof(parsed.features)) { return false; }
                for (size_t i = 0; i < vlen; ++i) { parsed.features[i] = v[i]; }
                parsed.features[vlen] = 0;
                const char *p = parsed.features;
                while (*p) {
                    const char *start = p;
                    while (*p && *p != ',') { ++p; }
                    if (!sdk_caps_token_valid(start, (size_t)(p - start))) { return false; }
                    if (*p == ',') {
                        ++p;
                        if (!*p) { return false; }
                    }
                }
                has_features = true;
            } else {
                return false;
            }
        }
        at = end < bytes ? end + 1 : bytes;
    }
    if (!has_sdk || !has_abi || !has_arch || !has_features) { return false; }
    if (!has_minor && parsed.syscall_abi == 1 && sdk_abi_has(&parsed, "abi_v1_1")) { parsed.syscall_abi_minor = 1; }
    *out = parsed;
    return true;
}

static inline void
sdk_compat_reason(char reason[SDK_REASON_MAX], const char *a, uint32_t req, const char *b, uint32_t have, const char *c)
{
    if (!reason) { return; }
    char *p = reason, *end = reason + SDK_REASON_MAX;
    p = sdk_caps_append(p, end, a);
    p = sdk_caps_append_u32(p, end, req);
    p = sdk_caps_append(p, end, b);
    p = sdk_caps_append_u32(p, end, have);
    (void)sdk_caps_append(p, end, c);
}

static inline bool
sdk_compat_check(const char *text, size_t bytes, const struct sdk_abi_info *host, char reason[SDK_REASON_MAX])
{
    if (reason) { reason[0] = 0; }
    if (!text || !bytes || bytes > SDK_COMPAT_MAX || !host) {
        if (reason) { sdk_caps_copy(reason, SDK_REASON_MAX, "invalid compat.txt"); }
        return false;
    }
    for (size_t i = 0; i < bytes; ++i) {
        if (!text[i]) {
            if (reason) { sdk_caps_copy(reason, SDK_REASON_MAX, "invalid compat.txt"); }
            return false;
        }
    }
    uint32_t req_sdk = 0, req_abi = 0, req_minor = 0;
    unsigned req_arch = PACKAGE_ARCH_ANY;
    char req_features[SDK_FEATURES_MAX] = {0};
    bool has_sdk = false, has_abi = false, has_minor = false, has_arch = false, has_req = false;
    size_t at = 0;
    while (at < bytes) {
        size_t end = at;
        while (end < bytes && text[end] != '\n') { ++end; }
        size_t len = end - at;
        if (len && text[at + len - 1] == '\r') { --len; }
        if (len) {
            size_t eq = 0;
            while (eq < len && text[at + eq] != '=') { ++eq; }
            if (!eq || eq == len) {
                if (reason) { sdk_caps_copy(reason, SDK_REASON_MAX, "invalid compat.txt"); }
                return false;
            }
            char key[16];
            if (eq >= sizeof(key)) {
                if (reason) { sdk_caps_copy(reason, SDK_REASON_MAX, "invalid compat.txt"); }
                return false;
            }
            for (size_t i = 0; i < eq; ++i) { key[i] = text[at + i]; }
            key[eq] = 0;
            const char *v = text + at + eq + 1;
            size_t vlen = len - eq - 1;
            if (sdk_caps_eq(key, "sdk")) {
                if (has_sdk || !sdk_caps_parse_u32(v, vlen, &req_sdk)) {
                    if (reason) { sdk_caps_copy(reason, SDK_REASON_MAX, "invalid compat.txt"); }
                    return false;
                }
                has_sdk = true;
            } else if (sdk_caps_eq(key, "abi")) {
                if (has_abi || !sdk_caps_parse_u32(v, vlen, &req_abi)) {
                    if (reason) { sdk_caps_copy(reason, SDK_REASON_MAX, "invalid compat.txt"); }
                    return false;
                }
                has_abi = true;
            } else if (sdk_caps_eq(key, "abi_minor")) {
                if (has_minor || !sdk_caps_parse_u32_any(v, vlen, &req_minor)) {
                    if (reason) { sdk_caps_copy(reason, SDK_REASON_MAX, "invalid compat.txt"); }
                    return false;
                }
                has_minor = true;
            } else if (sdk_caps_eq(key, "arch")) {
                char arch_name[16];
                if (has_arch || !vlen || vlen >= sizeof(arch_name)) {
                    if (reason) { sdk_caps_copy(reason, SDK_REASON_MAX, "invalid compat.txt"); }
                    return false;
                }
                for (size_t i = 0; i < vlen; ++i) { arch_name[i] = v[i]; }
                arch_name[vlen] = 0;
                if (!package_arch_parse(arch_name, &req_arch)) {
                    if (reason) { sdk_caps_copy(reason, SDK_REASON_MAX, "invalid compat.txt"); }
                    return false;
                }
                has_arch = true;
            } else if (sdk_caps_eq(key, "requires")) {
                if (has_req || !vlen || vlen >= sizeof(req_features)) {
                    if (reason) { sdk_caps_copy(reason, SDK_REASON_MAX, "invalid compat.txt"); }
                    return false;
                }
                for (size_t i = 0; i < vlen; ++i) { req_features[i] = v[i]; }
                req_features[vlen] = 0;
                const char *p = req_features;
                while (*p) {
                    const char *start = p;
                    while (*p && *p != ',') { ++p; }
                    if (!sdk_caps_token_valid(start, (size_t)(p - start))) {
                        if (reason) { sdk_caps_copy(reason, SDK_REASON_MAX, "invalid compat.txt"); }
                        return false;
                    }
                    if (*p == ',') {
                        ++p;
                        if (!*p) {
                            if (reason) { sdk_caps_copy(reason, SDK_REASON_MAX, "invalid compat.txt"); }
                            return false;
                        }
                    }
                }
                has_req = true;
            } else {
                if (reason) { sdk_caps_copy(reason, SDK_REASON_MAX, "invalid compat.txt"); }
                return false;
            }
        }
        at = end < bytes ? end + 1 : bytes;
    }
    if (has_sdk && req_sdk > host->sdk_version) {
        sdk_compat_reason(reason, "requires sdk=", req_sdk, " (supported <=", host->sdk_version, ")");
        return false;
    }
    if (has_abi && req_abi > host->syscall_abi) {
        sdk_compat_reason(reason, "requires abi=", req_abi, " (supported <=", host->syscall_abi, ")");
        return false;
    }
    if (has_minor && (!has_abi || req_abi != host->syscall_abi || req_minor > host->syscall_abi_minor)) {
        sdk_compat_reason(reason, "requires abi_minor=", req_minor, " (supported <=", host->syscall_abi_minor, ")");
        return false;
    }
    if (has_arch && req_arch != PACKAGE_ARCH_ANY && req_arch != host->arch) {
        if (reason) {
            char *p = reason, *end = reason + SDK_REASON_MAX;
            p = sdk_caps_append(p, end, "requires arch=");
            p = sdk_caps_append(p, end, package_arch_name(req_arch));
            p = sdk_caps_append(p, end, " (host ");
            p = sdk_caps_append(p, end, package_arch_name(host->arch));
            (void)sdk_caps_append(p, end, ")");
        }
        return false;
    }
    if (has_req && req_features[0]) {
        const char *p = req_features;
        while (*p) {
            const char *start = p;
            while (*p && *p != ',') { ++p; }
            char token[40];
            size_t len = (size_t)(p - start);
            if (len >= sizeof(token)) {
                if (reason) { sdk_caps_copy(reason, SDK_REASON_MAX, "invalid compat.txt"); }
                return false;
            }
            for (size_t i = 0; i < len; ++i) { token[i] = start[i]; }
            token[len] = 0;
            if (!sdk_abi_has(host, token)) {
                if (reason) {
                    char *r = reason, *end = reason + SDK_REASON_MAX;
                    r = sdk_caps_append(r, end, "missing capability ");
                    (void)sdk_caps_append(r, end, token);
                }
                return false;
            }
            if (*p == ',') { ++p; }
        }
    }
    return true;
}

#endif
