#include "package_catalog.h"

static const char next_rollback[] = "/data/.pkg/rollback.next";
static const char rollback_path[] = "/data/.pkg/rollback";
size_t package_length(const char *s)
{
    size_t n = 0;
    while (s[n]) { ++n; }
    return n;
}
bool package_same(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}
char *package_append(char *to, const char *from)
{
    while (*from) { *to++ = *from++; }
    *to = 0;
    return to;
}
void package_copy(void *to, const void *from, size_t n)
{
    unsigned char *a = to;
    const unsigned char *b = from;
    while (n--) { *a++ = *b++; }
}
void package_digest(const void *p, size_t n, unsigned char out[32])
{
    struct sha256 sum;
    sha256_init(&sum);
    sha256_update(&sum, p, n);
    sha256_final(&sum, out);
}
bool package_label(const char *value, size_t cap, bool version)
{
    if (!value[0]) { return false; }
    for (size_t i = 0; i < cap; ++i) {
        char c = value[i];
        if (!c) { return true; }
        bool alnum = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
        if (version) { alnum |= c >= 'A' && c <= 'Z'; }
        if (!alnum && !(i && (c == '-' || c == '_' || (version && (c == '.' || c == '+'))))) { return false; }
    }
    return false;
}
bool package_filename(const char *value)
{
    if (!value[0]) { return false; }
    for (unsigned i = 0; i < PATHS; ++i) {
        char c = value[i];
        if (!c) { return true; }
        bool alnum = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
        if (!alnum && !(i && (c == '-' || c == '_' || c == '.'))) { return false; }
    }
    return false;
}
static bool valid_id(const struct identity *id)
{ return package_label(id->name, sizeof(id->name), false) && package_label(id->version, sizeof(id->version), true); }
bool package_same_id(const struct identity *a, const struct identity *b)
{ return package_same(a->name, b->name) && package_same(a->version, b->version); }
static bool valid_release(const struct release *r)
{
    if (!valid_id(&r->id) || !r->file_count || r->file_count > FILES || r->dep_count > DEPS) { return false; }
    for (unsigned i = 0; i < r->file_count; ++i) {
        if (!package_filename(r->files[i].name) || r->files[i].bytes > PACKAGE_MEMBER_MAX_V2) { return false; }
        for (unsigned j = 0; j < i; ++j) {
            if (package_same(r->files[i].name, r->files[j].name)) { return false; }
        }
    }
    for (unsigned i = 0; i < r->dep_count; ++i) {
        if (!valid_id(&r->deps[i]) || package_same(r->id.name, r->deps[i].name)) { return false; }
        for (unsigned j = 0; j < i; ++j) {
            if (package_same(r->deps[i].name, r->deps[j].name)) { return false; }
        }
    }
    return true;
}
static const unsigned char *take(struct cursor *c, size_t n)
{
    if (n > c->remaining) { return NULL; }
    const unsigned char *p = c->p;
    c->p += n;
    c->remaining -= n;
    return p;
}
static uint32_t little32(const unsigned char *p)
{ return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
enum fs_result package_data_writable_volume(struct vfs_volume_info *out)
{
    struct vfs_volume_info volume = {0};
    enum fs_result result = vfs_data_mounted() ? vfs_volume_info("/data", &volume) : FS_NOT_READY;
    if (result != FS_OK) { return result; }
    if (volume.version != 5 && volume.version != 7) { return FS_UNSUPPORTED; }
    if (volume.flags & VFS_READONLY) { return FS_READ_ONLY; }
    if (out) { *out = volume; }
    return FS_OK;
}
void package_set_private_mode(const char *path, unsigned mode)
{
    enum fs_result r = vfs_chmod(path, mode);
    (void)r;
}
static const char fresh_path[] = "/data/.pkg/freshness";
enum fs_result package_read_fresh(struct fresh_record *current)
{
    if (!vfs_data_mounted()) {
        *current = (struct fresh_record){0};
        return FS_OK;
    }
    size_t got = 0;
    uint32_t size;
    vfs_package_edit(true);
    enum fs_result r = vfs_file_size(fresh_path, &size);
    if (r == FS_OK) { r = vfs_read(fresh_path, 0, current, sizeof(*current), &got); }
    vfs_package_edit(false);
    if (r == FS_NOT_FOUND) {
        *current = (struct fresh_record){0};
        return FS_OK;
    }
    if (r == FS_OK &&
        (got != sizeof(*current) || size != sizeof(*current) || !crypto_equal(current->magic, "OUROSFRS", 8) ||
         !current->sequence || !current->expires)) {
        return FS_CORRUPT;
    }
    return r;
}
enum fs_result package_save_fresh(const struct fresh_record *record)
{
    enum fs_result r = package_data_writable_volume(NULL);
    if (r != FS_OK) { return r; }
    vfs_package_edit(true);
    r = vfs_mkdir(package_root);
    if (r == FS_OK || r == FS_EXISTS) {
        package_set_private_mode(package_root, 0700);
        r = vfs_write(fresh_path, record, sizeof(*record));
        if (r == FS_OK) {
            package_set_private_mode(fresh_path, 0600);
            r = vfs_data_sync();
        }
    }
    vfs_package_edit(false);
    return r;
}
enum fs_result
package_verify_index(const char *path, const unsigned char *body, uint32_t bytes, struct fresh_record *next)
{
    unsigned char index[PACKAGE_DISCOVERY_BYTES_MAX], hash[32];
    uint32_t size;
    size_t read;
    enum fs_result result = vfs_file_size(path, &size);
    if (result != FS_OK) { return result; }
    if (size != PACKAGE_INDEX_BYTES &&
        (size < PACKAGE_DISCOVERY_HEADER + PACKAGE_SIGNATURE_BYTES || size > sizeof(index))) {
        return FS_CORRUPT;
    }
    result = vfs_read(path, 0, index, size, &read);
    if (result != FS_OK) { return result; }
    if (read != size) { return FS_IO; }
    package_digest(body, bytes, hash);
    struct fresh_record previous;
    result = package_read_fresh(&previous);
    if (result != FS_OK) { return result; }
    if (size == PACKAGE_FRESH_BYTES && crypto_equal(index, PACKAGE_FRESH_MAGIC, 8)) {
        struct utc_sample now;
        if (system_utc(&now) != UTC_OK || !package_fresh_valid(index, size, package_host_arch(), now.seconds) ||
            package_u32_le(index + 40) != bytes || !crypto_equal(index + 48, hash, 32) ||
            !package_signature_trusted(index + 80, index, PACKAGE_FRESH_BODY, index + PACKAGE_FRESH_BODY)) {
            return FS_ACCESS;
        }
        *next = (struct fresh_record){
            .magic = {'O', 'U', 'R', 'O', 'S', 'F', 'R', 'S'},
            .sequence = package_u64_le(index + 16),
            .expires = package_u64_le(index + 32)};
        package_digest(index, PACKAGE_FRESH_BODY, next->metadata);
        package_copy(next->catalog, hash, 32);
        if (next->sequence < previous.sequence ||
            (next->sequence == previous.sequence && !crypto_equal(next->metadata, previous.metadata, 32))) {
            return FS_ACCESS;
        }
        if (next->sequence == previous.sequence) { next->sequence = 0; }
        return FS_OK;
    }
    if (previous.sequence) { return FS_ACCESS; }
    if (size == PACKAGE_INDEX_BYTES && crypto_equal(index, PACKAGE_INDEX_MAGIC, 8)) {
        if (little32(index + PACKAGE_INDEX_LENGTH) != bytes || little32(index + PACKAGE_INDEX_LENGTH + 4) ||
            !crypto_equal(hash, index + PACKAGE_INDEX_DIGEST, 32) ||
            !package_signature_trusted(
                index + PACKAGE_INDEX_KEY, index, PACKAGE_INDEX_HEADER, index + PACKAGE_INDEX_HEADER)) {
            return FS_CORRUPT;
        }
        return FS_OK;
    }
    if (!package_discovery_select(index, size, package_host_arch(), NULL)) { return FS_CORRUPT; }
    size_t signed_len = size - PACKAGE_SIGNATURE_BYTES;
    if (!package_signature_trusted(index + PACKAGE_DISCOVERY_KEY, index, signed_len, index + signed_len)) {
        return FS_CORRUPT;
    }
    unsigned host = package_host_arch();
    bool saw_host = false, saw_any = false, matched_host = false, matched_any = false, matched_foreign = false;
    for (unsigned i = 0; i < index[8]; ++i) {
        const unsigned char *row = index + PACKAGE_DISCOVERY_HEADER + (size_t)i * PACKAGE_DISCOVERY_ROW;
        uint32_t row_bytes = package_u32_le(row + 4);
        unsigned row_arch = row[0];
        bool same_body = row_bytes == bytes && crypto_equal(hash, row + 8, 32);
        if (row_arch == host) {
            saw_host = true;
            matched_host |= same_body;
        } else if (row_arch == PACKAGE_ARCH_ANY) {
            saw_any = true;
            matched_any |= same_body;
        } else {
            matched_foreign |= same_body;
        }
    }
    if (matched_host || (!saw_host && matched_any)) { return FS_OK; }
    return (matched_foreign || (!saw_host && !saw_any)) ? FS_UNSUPPORTED : FS_CORRUPT;
}
bool package_verified_catalog(const unsigned char *raw, size_t bytes, struct catalog *repo)
{
    if (bytes < PACKAGE_HEADER_BYTES + PACKAGE_SIGNATURE_BYTES) { return false; }
    bool v1 = crypto_equal(raw, PACKAGE_MAGIC, 8), v3 = crypto_equal(raw, PACKAGE_MAGIC_V3, 8);
    bool v2 = v3 || crypto_equal(raw, PACKAGE_MAGIC_V2, 8);
    unsigned limit = v2 ? CATALOG : PACKAGE_RELEASES_V1;
    if ((!v1 && !v2) || !raw[8] || raw[8] > limit) { return false; }
    for (unsigned i = 9; i < 16; ++i) {
        if (raw[i]) { return false; }
    }
    unsigned char hash[32];
    size_t signed_bytes = bytes - PACKAGE_SIGNATURE_BYTES;
    if (!package_signature_trusted(raw + 16, raw, signed_bytes, raw + signed_bytes)) { return false; }
    struct cursor c = {raw + PACKAGE_HEADER_BYTES, signed_bytes - PACKAGE_HEADER_BYTES};
    unsigned host = package_host_arch();
    repo->count = raw[8];
    package_digest(raw + 16, 64, repo->origin.signer);
    package_digest(raw, bytes, repo->origin.catalog);
    for (unsigned i = 0; i < repo->count; ++i) {
        struct bundle *b = &repo->bundles[i];
        struct release *r = &b->release;
        size_t meta = v2 ? 3u : 2u;
        const unsigned char *p = take(&c, sizeof(r->id) + meta);
        if (!p) { return false; }
        package_copy(&r->id, p, sizeof(r->id));
        if (v2) {
            b->arch = p[sizeof(r->id)];
            r->file_count = p[sizeof(r->id) + 1];
            r->dep_count = p[sizeof(r->id) + 2];
            if (b->arch > PACKAGE_ARCH_MAX) { return false; }
        } else {
            b->arch = PACKAGE_ARCH_ANY;
            r->file_count = p[sizeof(r->id)];
            r->dep_count = p[sizeof(r->id) + 1];
        }
        if (!valid_id(&r->id) || !r->file_count || r->file_count > FILES || r->dep_count > DEPS) { return false; }
        for (unsigned j = 0; j < i; ++j) {
            if (package_same_id(&r->id, &repo->bundles[j].release.id) && (!v2 || b->arch == repo->bundles[j].arch)) {
                return false;
            }
        }
        p = take(&c, r->dep_count * sizeof(r->deps[0]));
        if (!p) { return false; }
        package_copy(r->deps, p, r->dep_count * sizeof(r->deps[0]));
        for (unsigned j = 0; j < r->file_count; ++j) {
            struct member *member = &r->files[j];
            p = take(&c, PATHS + 4 + 32);
            if (!p) { return false; }
            package_copy(member->name, p, PATHS);
            member->bytes = little32(p + PATHS);
            package_copy(member->digest, p + PATHS + 4, 32);
            if (!package_filename(member->name) || member->bytes > (v2 ? PACKAGE_MEMBER_MAX_V2 : PACKAGE_MEMBER_MAX)) {
                return false;
            }
            b->delta[j] = false;
            b->payload_bytes[j] = member->bytes;
            if (v3) {
                p = take(&c, PACKAGE_DELTA_RECORD);
                if (!p || p[0] > PACKAGE_MEMBER_DELTA) { return false; }
                b->delta[j] = p[0] == PACKAGE_MEMBER_DELTA;
                package_copy(b->base[j], p + 1, 32);
                b->payload_bytes[j] = little32(p + 33);
                if (b->payload_bytes[j] > PACKAGE_MEMBER_MAX_V2 ||
                    (!b->delta[j] && b->payload_bytes[j] != member->bytes) ||
                    (b->delta[j] && package_same(member->name, "compat.txt"))) {
                    return false;
                }
            }
            b->payload[j] = take(&c, b->payload_bytes[j]);
            if (!b->payload[j]) { return false; }
            /* A delta is checked once rebuilt against the installed base. */
            if (b->delta[j]) { continue; }
            package_digest(b->payload[j], member->bytes, hash);
            if (!crypto_equal(hash, member->digest, 32)) { return false; }
            if (package_same(member->name, "main.elf")) {
                if (!v2 || b->arch == host || b->arch == PACKAGE_ARCH_ANY) {
                    struct app_image_plan image;
                    if (app_elf_plan(b->payload[j], member->bytes, &image) != APP_ELF_OK) { return false; }
                } else {
                    uint16_t machine = 0;
                    if (!app_elf_machine(b->payload[j], member->bytes, &machine) ||
                        machine != package_arch_elf_machine(b->arch)) {
                        return false;
                    }
                }
            }
        }
        if (!valid_release(r)) { return false; }
    }
    return c.remaining == 0;
}
int package_find(const struct registry *state, const char *name)
{
    for (unsigned i = 0; i < ACTIVE; ++i) {
        if (state->apps[i].slot && package_same(name, state->apps[i].id.name)) { return (int)i; }
    }
    return -1;
}
bool package_dependencies(const struct registry *state)
{
    unsigned pending = 0, ready = 0;
    for (unsigned i = 0; i < ACTIVE; ++i) {
        const struct release *r = &state->apps[i];
        if (!r->slot) { continue; }
        pending |= 1u << i;
        for (unsigned j = 0; j < r->dep_count; ++j) {
            int found = package_find(state, r->deps[j].name);
            if (found < 0 || !package_same_id(&r->deps[j], &state->apps[found].id)) { return false; }
        }
    }
    while (pending) {
        unsigned before = pending;
        for (unsigned i = 0; i < ACTIVE; ++i) {
            if (!(pending & (1u << i))) { continue; }
            const struct release *r = &state->apps[i];
            bool satisfied = true;
            for (unsigned j = 0; j < r->dep_count; ++j) {
                int dep = package_find(state, r->deps[j].name);
                if (!(ready & (1u << (unsigned)dep))) {
                    satisfied = false;
                    break;
                }
            }
            if (satisfied) {
                pending &= ~(1u << i);
                ready |= 1u << i;
            }
        }
        if (pending == before) { return false; }
    }
    return true;
}
enum fs_result package_load_registry(struct registry *state)
{
    *state = (struct registry){.magic = {'O', 'U', 'R', 'O', 'S', 'P', 'K', '2'}};
    uint32_t size;
    enum fs_result result = vfs_file_size(package_index_path, &size);
    if (result == FS_NOT_FOUND) { return FS_OK; }
    if (result != FS_OK) { return result; }
    bool legacy = size == offsetof(struct registry, origins);
    if (!legacy && size != sizeof(*state)) { return FS_CORRUPT; }
    size_t bytes;
    result = vfs_read(package_index_path, 0, state, size, &bytes);
    if (result != FS_OK) { return result; }
    if (bytes != size || !crypto_equal(state->magic, legacy ? "OUROSPK1" : "OUROSPK2", 8)) { return FS_CORRUPT; }
    state->magic[7] = '2';
    for (unsigned i = 0; i < ACTIVE; ++i) {
        const struct release *r = &state->apps[i];
        if (r->slot && (r->slot > 2 || !valid_release(r))) { return FS_CORRUPT; }
    }
    for (unsigned i = 0; i < ACTIVE; ++i) {
        const struct release *r = &state->apps[i];
        if (r->slot && package_find(state, r->id.name) != (int)i) { return FS_CORRUPT; }
    }
    return package_dependencies(state) ? FS_OK : FS_CORRUPT;
}
enum fs_result package_load_rollback(struct rollback_table *rb, bool *exists_out)
{
    *rb = (struct rollback_table){.magic = {'O', 'U', 'R', 'O', 'S', 'R', 'B', '1'}};
    if (exists_out) { *exists_out = false; }
    uint32_t size;
    enum fs_result result = vfs_file_size(rollback_path, &size);
    if (result == FS_NOT_FOUND) { return FS_OK; }
    if (result != FS_OK) { return result; }
    if (size != sizeof(*rb)) { return FS_CORRUPT; }
    size_t bytes = 0;
    result = vfs_read(rollback_path, 0, rb, sizeof(*rb), &bytes);
    if (result != FS_OK) { return result; }
    if (bytes != sizeof(*rb) || !crypto_equal(rb->magic, "OUROSRB1", 8)) { return FS_CORRUPT; }
    for (unsigned i = 0; i < ACTIVE; ++i) {
        const struct release *r = &rb->prev[i];
        if (r->slot && (r->slot > 2 || !valid_release(r))) { return FS_CORRUPT; }
    }
    if (exists_out) { *exists_out = true; }
    return FS_OK;
}
enum fs_result package_save_rollback(const struct rollback_table *rb)
{
    enum fs_result result = vfs_write(next_rollback, rb, sizeof(*rb));
    if (result != FS_OK) { return result; }
    package_set_private_mode(next_rollback, 0600);
    result = vfs_data_sync();
    if (result != FS_OK) { return result; }
    result = vfs_publish("/", next_rollback, rollback_path);
    return result == FS_OK ? vfs_data_sync() : result;
}
void package_application_dir(char out[RAMFS_PATH_MAX], const char *name, unsigned slot)
{
    char *end = package_append(out, package_root);
    *end++ = '/';
    end = package_append(end, name);
    *end++ = '-';
    *end++ = (char)('0' + slot);
    *end = 0;
}
void package_member_path(char out[RAMFS_PATH_MAX], const struct release *r, const char *name)
{
    package_application_dir(out, r->id.name, r->slot);
    char *end = out + package_length(out);
    *end++ = '/';
    package_append(end, name);
}
enum fs_result package_path(const char *name, char out[RAMFS_PATH_MAX])
{
    if (!package_label(name, NAMES, false)) { return FS_INVALID_PATH; }
    struct registry state;
    enum fs_result result = package_load_registry(&state);
    if (result != FS_OK) { return result; }
    int index = package_find(&state, name);
    if (index < 0) { return FS_NOT_FOUND; }
    package_application_dir(out, name, state.apps[index].slot);
    return FS_OK;
}
enum fs_result package_verify_member(const char *path, const struct member *member)
{
    uint32_t size;
    enum fs_result result = vfs_file_size(path, &size);
    if (result != FS_OK) { return result; }
    if (size != member->bytes) { return FS_CORRUPT; }
    struct sha256 sum;
    sha256_init(&sum);
    unsigned char buffer[512], hash[32];
    for (uint32_t offset = 0; offset < size;) {
        size_t bytes, want = size - offset;
        if (want > sizeof(buffer)) { want = sizeof(buffer); }
        result = vfs_read(path, offset, buffer, want, &bytes);
        if (result != FS_OK) { return result; }
        if (bytes != want) { return FS_IO; }
        sha256_update(&sum, buffer, bytes);
        offset += (uint32_t)bytes;
    }
    sha256_final(&sum, hash);
    return crypto_equal(hash, member->digest, 32) ? FS_OK : FS_CORRUPT;
}

void package_desktop_entries(struct proc_output *out)
{
    struct registry state;
    if (package_load_registry(&state) != FS_OK) { return; }
    for (unsigned i = 0; i < ACTIVE; ++i) {
        const struct release *r = &state.apps[i];
        if (!r->slot) { continue; }
        const struct member *main = NULL, *association = NULL;
        for (unsigned j = 0; j < r->file_count; ++j) {
            if (package_same(r->files[j].name, "main.elf")) { main = &r->files[j]; }
            if (package_same(r->files[j].name, "desktop.txt")) { association = &r->files[j]; }
        }
        if (!main) { continue; }
        char path[RAMFS_PATH_MAX], ext[16] = {0};
        if (association) {
            package_member_path(path, r, association->name);
            size_t bytes = 0;
            if (association->bytes >= sizeof(ext) || package_verify_member(path, association) != FS_OK ||
                vfs_read(path, 0, ext, sizeof(ext) - 1, &bytes) != FS_OK || bytes != association->bytes || bytes < 2 ||
                ext[0] != '.') {
                continue;
            }
            bool valid = true;
            for (size_t j = 1; j < bytes; ++j) {
                char c = ext[j];
                valid &= (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
            }
            if (!valid) { continue; }
        }
        package_member_path(path, r, main->name);
        proc_text(out, r->id.name);
        proc_text(out, " ");
        proc_text(out, path);
        proc_text(out, " ");
        proc_text(out, ext[0] ? ext : "-");
        proc_text(out, "\n");
    }
}
enum fs_result package_verify_release(const struct release *r)
{
    for (unsigned i = 0; i < r->file_count; ++i) {
        char path[RAMFS_PATH_MAX];
        package_member_path(path, r, r->files[i].name);
        enum fs_result result = package_verify_member(path, &r->files[i]);
        if (result != FS_OK) { return result; }
    }
    return FS_OK;
}
static void kernel_abi_info(struct sdk_abi_info *out)
{
    sdk_abi_default(out);
    if (vfs_data_v7()) {
        size_t n = package_length(out->features);
        if (n + 4 < sizeof(out->features)) { package_append(out->features + n, ",v7"); }
    }
}
static enum fs_result check_compat_bytes(const struct identity *id, const unsigned char *data, size_t bytes)
{
    struct sdk_abi_info host;
    char reason[SDK_REASON_MAX];
    kernel_abi_info(&host);
    if (sdk_compat_check((const char *)data, bytes, &host, reason)) { return FS_OK; }
    console_write("Package incompatible ");
    console_write(id->name);
    console_write(" ");
    console_write(id->version);
    console_write(": ");
    console_write(reason);
    console_write("\n");
    return FS_UNSUPPORTED;
}
enum fs_result package_check_bundle_compat(const struct bundle *b)
{
    for (unsigned i = 0; i < b->release.file_count; ++i) {
        if (package_same(b->release.files[i].name, "compat.txt")) {
            return check_compat_bytes(&b->release.id, b->payload[i], b->release.files[i].bytes);
        }
    }
    return FS_OK;
}
enum fs_result package_check_release_compat(const struct release *r)
{
    for (unsigned i = 0; i < r->file_count; ++i) {
        if (!package_same(r->files[i].name, "compat.txt")) { continue; }
        char path[RAMFS_PATH_MAX];
        package_member_path(path, r, r->files[i].name);
        enum fs_result result = package_verify_member(path, &r->files[i]);
        if (result != FS_OK) { return result; }
        if (r->files[i].bytes > SDK_COMPAT_MAX) {
            console_write("Package incompatible ");
            console_write(r->id.name);
            console_write(" ");
            console_write(r->id.version);
            console_write(": invalid compat.txt\n");
            return FS_UNSUPPORTED;
        }
        unsigned char buf[SDK_COMPAT_MAX];
        size_t got = 0;
        result = vfs_read(path, 0, buf, r->files[i].bytes, &got);
        if (result != FS_OK) { return result; }
        if (got != r->files[i].bytes) { return FS_IO; }
        return check_compat_bytes(&r->id, buf, got);
    }
    return FS_OK;
}
bool package_ends_with(const char *s, const char *suffix)
{
    size_t sl = package_length(s), xl = package_length(suffix);
    return sl >= xl && package_same(s + sl - xl, suffix);
}
static bool is_config_member(const char *name)
{ return package_same(name, "config.txt") || package_ends_with(name, ".cfg") || package_ends_with(name, ".conf"); }
void package_print_short_hash(const unsigned char package_digest[32])
{
    static const char hex[] = "0123456789abcdef";
    for (unsigned i = 0; i < 8; ++i) {
        console_putc(hex[package_digest[i] >> 4]);
        console_putc(hex[package_digest[i] & 15]);
    }
}
void package_print_signed_delta(int64_t delta)
{
    if (delta > 0) {
        console_putc('+');
        console_u64((uint64_t)delta);
    } else if (delta < 0) {
        console_putc('-');
        console_u64((uint64_t)(-(delta + 1)) + 1);
    } else {
        console_putc('0');
    }
}
uint64_t package_release_total_bytes(const struct release *r)
{
    uint64_t total = 0;
    for (unsigned i = 0; i < r->file_count; ++i) { total += r->files[i].bytes; }
    return total;
}
static const struct member *find_member(const struct release *r, const char *name)
{
    if (!r) { return NULL; }
    for (unsigned i = 0; i < r->file_count; ++i) {
        if (package_same(r->files[i].name, name)) { return &r->files[i]; }
    }
    return NULL;
}
static bool text_has_nul(const unsigned char *data, size_t bytes)
{
    for (size_t i = 0; i < bytes; ++i) {
        if (!data[i]) { return true; }
    }
    return false;
}
static void print_diff_line(char prefix, const unsigned char *line, size_t len)
{
    console_putc(prefix);
    console_putc(' ');
    for (size_t i = 0; i < len && i < 72; ++i) {
        unsigned char c = line[i];
        console_putc((c >= 32 && c < 127) ? (char)c : '?');
    }
    console_write("\n");
}
static void
print_config_diff(const unsigned char *old_data, size_t old_len, const unsigned char *new_data, size_t new_len)
{
    if (old_len > 4096 || new_len > 4096 || text_has_nul(old_data, old_len) || text_has_nul(new_data, new_len)) {
        console_write("  (diff omitted: binary or >4096 bytes)\n");
        return;
    }
    size_t oa = 0, na = 0;
    unsigned emitted = 0;
    while (oa < old_len || na < new_len) {
        size_t oe = oa, ne = na;
        while (oe < old_len && old_data[oe] != '\n') { ++oe; }
        while (ne < new_len && new_data[ne] != '\n') { ++ne; }
        size_t ol = oe - oa, nl = ne - na;
        if (ol && old_data[oa + ol - 1] == '\r') { --ol; }
        if (nl && new_data[na + nl - 1] == '\r') { --nl; }
        bool equal =
            oa < old_len && na < new_len && ol == nl && (!ol || crypto_equal(old_data + oa, new_data + na, ol));
        if (!equal) {
            if (emitted >= 24) {
                console_write("  ... (diff truncated)\n");
                return;
            }
            if (oa < old_len) {
                print_diff_line('-', old_data + oa, ol);
                ++emitted;
            }
            if (na < new_len && emitted < 24) {
                print_diff_line('+', new_data + na, nl);
                ++emitted;
            }
        }
        oa = oe < old_len ? oe + 1 : old_len;
        na = ne < new_len ? ne + 1 : new_len;
    }
}
void package_preview_config_changes(const struct release *old_r, const struct bundle *new_b)
{
    const struct release *new_r = &new_b->release;
    for (unsigned i = 0; i < new_r->file_count; ++i) {
        const struct member *nm = &new_r->files[i];
        if (!is_config_member(nm->name)) { continue; }
        const struct member *om = find_member(old_r, nm->name);
        if (!om) {
            console_write("config ");
            console_write(new_r->id.name);
            console_write(" ");
            console_write(nm->name);
            console_write(": added (0B -> ");
            console_u64(nm->bytes);
            console_write("B)\n");
        } else if (om->bytes == nm->bytes && crypto_equal(om->digest, nm->digest, 32)) {
            console_write("config ");
            console_write(new_r->id.name);
            console_write(" ");
            console_write(nm->name);
            console_write(": unchanged (");
            console_u64(nm->bytes);
            console_write("B)\n");
        } else {
            console_write("config ");
            console_write(new_r->id.name);
            console_write(" ");
            console_write(nm->name);
            console_write(": modified (");
            console_u64(om->bytes);
            console_write("B -> ");
            console_u64(nm->bytes);
            console_write("B, ");
            package_print_short_hash(om->digest);
            console_write(" -> ");
            package_print_short_hash(nm->digest);
            console_write(")\n");
            if (new_b->delta[i]) {
                console_write("  (delta update)\n");
            } else if (om->bytes <= 4096 && nm->bytes <= 4096) {
                char path[RAMFS_PATH_MAX];
                package_member_path(path, old_r, om->name);
                unsigned char *old_buf = om->bytes ? kmalloc(om->bytes) : NULL;
                if (!om->bytes || old_buf) {
                    size_t got = 0;
                    enum fs_result r = om->bytes ? vfs_read(path, 0, old_buf, om->bytes, &got) : FS_OK;
                    if (r == FS_OK && got == om->bytes) {
                        print_config_diff(old_buf, got, new_b->payload[i], nm->bytes);
                    }
                    if (old_buf) { (void)kfree(old_buf); }
                }
            } else {
                console_write("  (diff omitted: >4096 bytes)\n");
            }
        }
    }
    if (!old_r) { return; }
    for (unsigned i = 0; i < old_r->file_count; ++i) {
        const struct member *om = &old_r->files[i];
        if (!is_config_member(om->name) || find_member(new_r, om->name)) { continue; }
        console_write("config ");
        console_write(new_r->id.name);
        console_write(" ");
        console_write(om->name);
        console_write(": removed (");
        console_u64(om->bytes);
        console_write("B -> 0B)\n");
    }
}

static struct {
    char directory[RAMFS_PATH_MAX];
    unsigned refs;
} library_pins[16];

bool package_link_retain(unsigned pin)
{
    if (!pin || pin > sizeof(library_pins) / sizeof(library_pins[0]) || !library_pins[pin - 1].refs ||
        library_pins[pin - 1].refs == UINT32_MAX) {
        return false;
    }
    ++library_pins[pin - 1].refs;
    return true;
}

void package_link_release(unsigned pin)
{
    if (pin && pin <= sizeof(library_pins) / sizeof(library_pins[0]) && library_pins[pin - 1].refs) {
        --library_pins[pin - 1].refs;
    }
}

static unsigned library_pin(const char *directory)
{
    unsigned empty = 0;
    for (unsigned i = 0; i < sizeof(library_pins) / sizeof(library_pins[0]); ++i) {
        if (!library_pins[i].refs) {
            if (!empty) { empty = i + 1; }
        } else if (package_same(directory, library_pins[i].directory)) {
            return package_link_retain(i + 1) ? i + 1 : 0;
        }
    }
    if (empty) {
        package_append(library_pins[empty - 1].directory, directory);
        library_pins[empty - 1].refs = 1;
    }
    return empty;
}

static unsigned dependency_set(const struct registry *state, unsigned index)
{
    unsigned pending = 1u << index, visited = 0;
    while (pending) {
        unsigned next = (unsigned)__builtin_ctz(pending);
        pending &= ~(1u << next);
        visited |= 1u << next;
        const struct release *r = &state->apps[next];
        for (unsigned j = 0; j < r->dep_count; ++j) {
            int dep = package_find(state, r->deps[j].name);
            if (dep >= 0 && !(visited & (1u << (unsigned)dep))) { pending |= 1u << (unsigned)dep; }
        }
    }
    return visited;
}

enum fs_result package_library(const char *program, const char *name, char path[RAMFS_PATH_MAX], unsigned *pin)
{
    for (unsigned i = 0; i < sizeof(package_root) - 1; ++i) {
        if (program[i] != package_root[i]) { return FS_NOT_FOUND; }
    }
    if (program[sizeof(package_root) - 1] != '/') { return FS_NOT_FOUND; }
    struct registry state;
    enum fs_result result = package_load_registry(&state);
    if (result != FS_OK) { return result; }
    unsigned selected = 0;
    for (unsigned i = 0; i < ACTIVE; ++i) {
        char main[RAMFS_PATH_MAX];
        if (!state.apps[i].slot) { continue; }
        package_member_path(main, &state.apps[i], "main.elf");
        if (package_same(main, program)) {
            selected = dependency_set(&state, i);
            break;
        }
    }
    if (!selected) { return FS_ACCESS; }
    char normalized[PATHS];
    size_t n = package_length(name);
    if (n >= sizeof(normalized)) { return FS_NOT_FOUND; }
    for (size_t i = 0; i <= n; ++i) {
        char c = name[i];
        normalized[i] = c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c;
    }
    const struct release *provider = NULL;
    const struct member *member = NULL;
    for (unsigned i = 0; i < ACTIVE; ++i) {
        const struct release *r = &state.apps[i];
        if (!(selected & (1u << i))) { continue; }
        for (unsigned j = 0; j < r->file_count; ++j) {
            if (!package_same(r->files[j].name, normalized)) { continue; }
            if (provider) { return FS_BUSY; }
            provider = r;
            member = &r->files[j];
        }
    }
    if (!provider) { return FS_NOT_FOUND; }
    package_member_path(path, provider, member->name);
    result = package_verify_member(path, member);
    if (result != FS_OK) { return result; }
    char directory[RAMFS_PATH_MAX];
    package_application_dir(directory, provider->id.name, provider->slot);
    *pin = library_pin(directory);
    return *pin ? FS_OK : FS_NO_NODES;
}

bool package_slot_busy(const char *path)
{
    if (process_service_uses_path(path)) { return true; }
    for (unsigned i = 0; i < sizeof(library_pins) / sizeof(library_pins[0]); ++i) {
        if (library_pins[i].refs && package_same(path, library_pins[i].directory)) { return true; }
    }
    return false;
}
static void print_hash(const unsigned char package_digest[32])
{
    static const char hex[] = "0123456789abcdef";
    unsigned any = 0;
    for (unsigned i = 0; i < 32; ++i) { any |= package_digest[i]; }
    if (!any) {
        console_write("unknown");
        return;
    }
    for (unsigned i = 0; i < 32; ++i) {
        console_putc(hex[package_digest[i] >> 4]);
        console_putc(hex[package_digest[i] & 15]);
    }
}

enum fs_result package_provenance(const char *name, bool verify)
{
    struct registry state;
    enum fs_result result = package_load_registry(&state);
    if (result != FS_OK) { return result; }
    if (name && package_find(&state, name) < 0) { return FS_NOT_FOUND; }
    for (unsigned i = 0; i < ACTIVE; ++i) {
        const struct release *r = &state.apps[i];
        if (!r->slot || (name && !package_same(name, r->id.name))) { continue; }
        console_write("Package ");
        console_write(r->id.name);
        console_write(" ");
        console_write(r->id.version);
        console_write(" signer=");
        print_hash(state.origins[i].signer);
        console_write(" catalog_sha256=");
        print_hash(state.origins[i].catalog);
        console_write("\n");
        for (unsigned f = 0; f < r->file_count; ++f) {
            char path[RAMFS_PATH_MAX];
            package_member_path(path, r, r->files[f].name);
            console_write(path);
            console_write(" sha256=");
            print_hash(r->files[f].digest);
            if (verify) {
                enum fs_result checked = package_verify_member(path, &r->files[f]);
                console_write(checked == FS_OK ? " verified" : checked == FS_CORRUPT ? " MISMATCH" : " unreadable");
                if (result == FS_OK && checked != FS_OK) { result = checked; }
            }
            console_write("\n");
        }
    }
    return result;
}
