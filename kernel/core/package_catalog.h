#ifndef OUROS_PACKAGE_CATALOG_H
#define OUROS_PACKAGE_CATALOG_H
#include "package.h"
#include "package_internal.h"
#include "console.h"
#include "crypto.h"
#include "compress.h"
#include "ecdsa.h"
#include "elf_app.h"
#include "heap.h"
#include "memory.h"
#include "mmu.h"
#include "package_format.h"
#include "process.h"
#include "user_abi.h"
#include "sha256.h"
#include "sdk_caps.h"
#include "trust_time.h"
#include "vfs.h"
#include "namespace.h"
#include "security_audit.h"

enum {
    NAMES = PACKAGE_NAME_BYTES,
    VERSIONS = PACKAGE_VERSION_BYTES,
    PATHS = PACKAGE_PATH_BYTES,
    FILES = PACKAGE_FILES,
    DEPS = PACKAGE_DEPS,
    ACTIVE = 4,
    CATALOG = PACKAGE_RELEASES,
    MAX_REPOSITORY = PACKAGE_CATALOG_MAX
};
struct identity {
    char name[NAMES], version[VERSIONS];
};
struct member {
    char name[PATHS];
    uint32_t bytes;
    unsigned char digest[32];
};
struct release {
    struct identity id, deps[DEPS];
    struct member files[FILES];
    unsigned char file_count, dep_count, slot;
};
struct provenance {
    unsigned char signer[32], catalog[32];
};
struct registry {
    char magic[8];
    struct release apps[ACTIVE];
    struct provenance origins[ACTIVE];
};
struct bundle {
    struct release release;
    const unsigned char *payload[FILES];
    unsigned char arch;
    /* Task 607: a delta member's payload patches the installed member whose
     * digest is base; payload_bytes is the payload's own length. */
    bool delta[FILES];
    uint32_t payload_bytes[FILES];
    unsigned char base[FILES][32];
};
struct catalog {
    struct bundle bundles[CATALOG];
    unsigned count;
    struct provenance origin;
};
struct cursor {
    const unsigned char *p;
    size_t remaining;
};
struct selection {
    const struct release *release;
    const struct bundle *bundle;
    bool ready;
};
struct plan {
    struct selection selected[ACTIVE];
    unsigned order[ACTIVE], count, ordered;
};
struct rollback_table {
    char magic[8];
    struct release prev[ACTIVE];
    struct provenance origins[ACTIVE];
};
struct fresh_record {
    char magic[8];
    uint64_t sequence, expires;
    unsigned char metadata[32], catalog[32];
};

size_t package_length(const char *s);
bool package_same(const char *a, const char *b);
char *package_append(char *to, const char *from);
void package_copy(void *to, const void *from, size_t n);
void package_digest(const void *p, size_t n, unsigned char out[32]);
bool package_label(const char *value, size_t cap, bool version);
bool package_filename(const char *value);
bool package_same_id(const struct identity *a, const struct identity *b);
enum fs_result package_read_fresh(struct fresh_record *current);
enum fs_result package_save_fresh(const struct fresh_record *record);
enum fs_result
package_verify_index(const char *path, const unsigned char *body, uint32_t bytes, struct fresh_record *next);
bool package_verified_catalog(const unsigned char *raw, size_t bytes, struct catalog *repo);
int package_find(const struct registry *state, const char *name);
bool package_dependencies(const struct registry *state);
enum fs_result package_load_registry(struct registry *state);
enum fs_result package_load_rollback(struct rollback_table *rb, bool *exists_out);
enum fs_result package_save_rollback(const struct rollback_table *rb);
void package_application_dir(char out[RAMFS_PATH_MAX], const char *name, unsigned slot);
void package_member_path(char out[RAMFS_PATH_MAX], const struct release *r, const char *name);
enum fs_result package_verify_member(const char *path, const struct member *member);
enum fs_result package_verify_release(const struct release *r);
enum fs_result package_check_bundle_compat(const struct bundle *b);
enum fs_result package_check_release_compat(const struct release *r);
bool package_ends_with(const char *s, const char *suffix);
void package_print_short_hash(const unsigned char package_digest[32]);
void package_print_signed_delta(int64_t delta);
uint64_t package_release_total_bytes(const struct release *r);
void package_preview_config_changes(const struct release *old_r, const struct bundle *new_b);
extern const char package_root[sizeof("/data/.pkg")];
extern const char package_index_path[sizeof("/data/.pkg/index")];
bool package_slot_busy(const char *path);
enum fs_result package_provenance(const char *name, bool verify);
#endif
