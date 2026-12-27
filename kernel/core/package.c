#include "package_catalog.h"
#include "package_delta.h"

static const char next_index[] = "/data/.pkg/index.next";
static const char catalog_path[] = "/data/.pkg/catalog";
const char package_index_path[] = "/data/.pkg/index";
const char package_root[] = "/data/.pkg";
static struct {
    bool valid;
    struct identity target;
    unsigned char plan_id[32], catalog_hash[32], index_hash[32];
} last_plan;
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
static unsigned install_cut;
static bool freshness_cut;
#endif
static bool package_checkpoint(unsigned boundary)
{
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
    if (install_cut == boundary) {
        console_write("Package cut point ");
        console_u64(boundary);
        console_write("\n");
        return true;
    }
#else
    (void)boundary;
#endif
    return false;
}
static void compute_plan_hashes(
    const struct plan *plan, const struct registry *old, const struct registry *next, const struct catalog *repo,
    unsigned char index_hash[32], unsigned char plan_id[32])
{
    package_digest(old, sizeof(*old), index_hash);
    struct sha256 sum;
    sha256_init(&sum);
    sha256_update(&sum, index_hash, 32);
    sha256_update(&sum, repo->origin.catalog, 32);
    unsigned char count = (unsigned char)plan->ordered;
    sha256_update(&sum, &count, 1);
    for (unsigned i = 0; i < plan->ordered; ++i) {
        const struct selection *s = &plan->selected[plan->order[i]];
        unsigned char kind = (unsigned char)(s->bundle ? 'S' : 'R');
        sha256_update(&sum, &kind, 1);
        sha256_update(&sum, &s->release->id, sizeof(s->release->id));
        int old_at = package_find(old, s->release->id.name);
        if (old_at >= 0) { sha256_update(&sum, &old->apps[old_at].id, sizeof(old->apps[old_at].id)); }
        int next_at = package_find(next, s->release->id.name);
        if (next_at >= 0) {
            const struct release *nr = &next->apps[next_at];
            sha256_update(&sum, &nr->slot, 1);
            sha256_update(&sum, &nr->file_count, 1);
            for (unsigned f = 0; f < nr->file_count; ++f) {
                sha256_update(&sum, nr->files[f].name, PATHS);
                sha256_update(&sum, &nr->files[f].bytes, 4);
                sha256_update(&sum, nr->files[f].digest, 32);
            }
        }
    }
    sha256_final(&sum, plan_id);
}

static enum fs_result
select_release(const struct catalog *repo, const struct registry *state, const struct identity *id, struct plan *plan)
{
    for (unsigned i = 0; i < plan->count; ++i) {
        const struct selection *s = &plan->selected[i];
        if (package_same(s->release->id.name, id->name)) {
            return s->ready && package_same_id(&s->release->id, id) ? FS_OK : FS_BUSY;
        }
    }
    if (plan->count == ACTIVE) { return FS_NO_NODES; }
    unsigned position = plan->count;
    struct selection *s = &plan->selected[position];
    int old = package_find(state, id->name);
    if (old >= 0 && package_same_id(&state->apps[old].id, id)) {
        s->release = &state->apps[old];
    } else {
        unsigned host = package_host_arch();
        const struct bundle *any = NULL;
        bool foreign = false;
        for (unsigned i = 0; i < repo->count; ++i) {
            const struct bundle *b = &repo->bundles[i];
            if (!package_same_id(&b->release.id, id)) { continue; }
            if (b->arch == host) {
                s->bundle = b;
                s->release = &b->release;
                break;
            }
            if (b->arch == PACKAGE_ARCH_ANY) {
                if (!any) { any = b; }
            } else {
                foreign = true;
            }
        }
        if (!s->release && any) {
            s->bundle = any;
            s->release = &any->release;
        }
        if (!s->release) { return foreign ? FS_UNSUPPORTED : FS_NOT_FOUND; }
    }
    ++plan->count;
    for (unsigned i = 0; i < s->release->dep_count; ++i) {
        enum fs_result result = select_release(repo, state, &s->release->deps[i], plan);
        if (result != FS_OK) { return result; }
    }
    s->ready = true;
    plan->order[plan->ordered++] = position;
    return FS_OK;
}
struct directory_files {
    char names[FILES][PATHS];
    uint64_t sizes[FILES];
    unsigned count;
    bool invalid;
};
static void remember_file(const char *name, bool dir, size_t bytes, void *opaque)
{
    struct directory_files *contents = opaque;
    if (dir || contents->count == FILES || !package_filename(name)) {
        contents->invalid = true;
        return;
    }
    contents->sizes[contents->count] = (uint64_t)bytes;
    package_append(contents->names[contents->count++], name);
}
static enum fs_result clear_slot_bytes(const char *name, unsigned slot, uint64_t *reclaimed)
{
    char path[RAMFS_PATH_MAX];
    package_application_dir(path, name, slot);
    if (package_slot_busy(path)) { return FS_BUSY; }
    struct directory_files contents = {0};
    enum fs_result result = vfs_list(path, remember_file, &contents);
    if (result == FS_NOT_FOUND) { return FS_OK; }
    if (result != FS_OK) { return result; }
    if (contents.invalid) { return FS_CORRUPT; }
    char *end = path + package_length(path);
    *end = '/';
    uint64_t bytes = 0;
    for (unsigned i = 0; i < contents.count; ++i) {
        package_append(end + 1, contents.names[i]);
        uint32_t actual = 0;
        uint64_t size = vfs_file_size(path, &actual) == FS_OK ? (uint64_t)actual : contents.sizes[i];
        result = vfs_remove(path, false);
        if (result != FS_OK) { return result; }
        bytes += size;
    }
    *end = 0;
    result = vfs_remove(path, true);
    if (result == FS_OK && reclaimed) { *reclaimed += bytes; }
    return result;
}
static enum fs_result clear_slot(const char *name, unsigned slot) { return clear_slot_bytes(name, slot, NULL); }

static bool parse_slot_dir(const char *name, char pkg_out[NAMES], unsigned *slot_out)
{
    size_t n = package_length(name);
    if (n < 3 || name[n - 2] != '-' || (name[n - 1] != '1' && name[n - 1] != '2')) { return false; }
    size_t base = n - 2;
    if (base >= NAMES) { return false; }
    package_copy(pkg_out, name, base);
    pkg_out[base] = 0;
    if (!package_label(pkg_out, NAMES, false)) { return false; }
    *slot_out = (unsigned)(name[n - 1] - '0');
    return true;
}
enum { PKG_SCAN_MAX = 32 };
struct pkg_root_entry {
    char name[RAMFS_PATH_MAX];
    bool dir;
    uint64_t bytes;
};
struct pkg_root_scan {
    struct pkg_root_entry entries[PKG_SCAN_MAX];
    unsigned count;
};
static void remember_pkg_entry(const char *name, bool dir, size_t bytes, void *opaque)
{
    struct pkg_root_scan *scan = opaque;
    if (scan->count == PKG_SCAN_MAX || package_length(name) >= RAMFS_PATH_MAX) { return; }
    struct pkg_root_entry *e = &scan->entries[scan->count++];
    package_append(e->name, name);
    e->dir = dir;
    e->bytes = (uint64_t)bytes;
}
static enum fs_result cleanup_unused(uint64_t *reclaimed_out, unsigned *kept_rollback_out, unsigned *kept_busy_out)
{
    uint64_t reclaimed = 0;
    unsigned kept_rollback = 0, kept_busy = 0;
    struct registry state;
    enum fs_result r = package_load_registry(&state);
    if (r != FS_OK) { return r; }
    struct rollback_table rb;
    bool rb_exists = false;
    enum fs_result rb_res = package_load_rollback(&rb, &rb_exists);
    bool rb_corrupt = rb_res != FS_OK;
    struct pkg_root_scan *scan = kmalloc(sizeof(*scan));
    if (!scan) { return FS_NO_MEMORY; }
    scan->count = 0;
    r = vfs_list(package_root, remember_pkg_entry, scan);
    if (r == FS_NOT_FOUND) {
        (void)kfree(scan);
        r = FS_OK;
        goto done;
    }
    if (r != FS_OK) {
        (void)kfree(scan);
        return r;
    }
    bool dirty = false;
    for (unsigned i = 0; i < scan->count; ++i) {
        const struct pkg_root_entry *e = &scan->entries[i];
        char full[RAMFS_PATH_MAX];
        if (package_length(package_root) + 1 + package_length(e->name) >= sizeof(full)) { continue; }
        char *end = package_append(full, package_root);
        *end++ = '/';
        package_append(end, e->name);
        if (!e->dir) {
            if (package_ends_with(e->name, ".next")) {
                uint32_t actual = 0;
                uint64_t size = vfs_file_size(full, &actual) == FS_OK ? (uint64_t)actual : e->bytes;
                if (vfs_remove(full, false) == FS_OK) {
                    reclaimed += size;
                    dirty = true;
                }
            }
            continue;
        }
        char pkg[NAMES];
        unsigned slot = 0;
        if (!parse_slot_dir(e->name, pkg, &slot)) { continue; }
        if (package_slot_busy(full)) {
            ++kept_busy;
            continue;
        }
        int at = package_find(&state, pkg);
        if (at >= 0 && state.apps[at].slot == slot) { continue; }
        if (at >= 0 &&
            (rb_corrupt ||
             (rb_exists && rb.prev[at].slot == slot && package_same(rb.prev[at].id.name, pkg) &&
              package_verify_release(&rb.prev[at]) == FS_OK))) {
            ++kept_rollback;
            continue;
        }
        uint64_t removed = 0;
        if (clear_slot_bytes(pkg, slot, &removed) == FS_OK) {
            reclaimed += removed;
            dirty = true;
        }
    }
    (void)kfree(scan);
    if (dirty) { r = vfs_data_sync(); }
done:
    if (reclaimed_out) { *reclaimed_out = reclaimed; }
    if (kept_rollback_out) { *kept_rollback_out = kept_rollback; }
    if (kept_busy_out) { *kept_busy_out = kept_busy; }
    return r;
}
static enum fs_result prune_package(const char *name, uint64_t *reclaimed_out)
{
    struct registry state;
    enum fs_result r = package_load_registry(&state);
    if (r != FS_OK) { return r; }
    int at = package_find(&state, name);
    if (at < 0) { return FS_NOT_FOUND; }
    unsigned inactive = state.apps[at].slot == 1 ? 2 : 1;
    uint64_t reclaimed = 0;
    r = clear_slot_bytes(name, inactive, &reclaimed);
    if (r != FS_OK) { return r; }
    struct rollback_table rb;
    bool rb_exists = false;
    if (package_load_rollback(&rb, &rb_exists) == FS_OK && rb_exists && rb.prev[at].slot == inactive) {
        rb.prev[at] = (struct release){0};
        rb.origins[at] = (struct provenance){0};
        r = package_save_rollback(&rb);
        if (r != FS_OK) { return r; }
    } else {
        r = vfs_data_sync();
        if (r != FS_OK) { return r; }
    }
    if (reclaimed_out) { *reclaimed_out = reclaimed; }
    return FS_OK;
}
static enum fs_result rollback_package(const char *name, char version_out[VERSIONS])
{
    struct registry state;
    enum fs_result r = package_load_registry(&state);
    if (r != FS_OK) { return r; }
    int at = package_find(&state, name);
    if (at < 0) { return FS_NOT_FOUND; }
    struct rollback_table rb;
    bool rb_exists = false;
    r = package_load_rollback(&rb, &rb_exists);
    if (r != FS_OK) { return r; }
    if (!rb_exists || !rb.prev[at].slot || rb.prev[at].slot == state.apps[at].slot ||
        !package_same(rb.prev[at].id.name, name)) {
        return FS_NOT_FOUND;
    }
    r = package_verify_release(&rb.prev[at]);
    if (r != FS_OK) { return r; }
    r = package_check_release_compat(&rb.prev[at]);
    if (r != FS_OK) { return r; }
    struct registry candidate = state;
    candidate.apps[at] = rb.prev[at];
    candidate.origins[at] = rb.origins[at];
    if (!package_dependencies(&candidate)) { return FS_BUSY; }
    struct release previous = state.apps[at];
    struct provenance previous_origin = state.origins[at];
    rb.prev[at] = previous;
    rb.origins[at] = previous_origin;
    r = vfs_write(next_index, &candidate, sizeof(candidate));
    if (r != FS_OK) { return r; }
    package_set_private_mode(next_index, 0600);
    r = vfs_data_sync();
    if (r != FS_OK) { return r; }
    r = vfs_publish("/", next_index, package_index_path);
    if (r != FS_OK) { return r; }
    r = vfs_data_sync();
    if (r != FS_OK) { return r; }
    r = package_save_rollback(&rb);
    if (r == FS_OK && version_out) { package_append(version_out, candidate.apps[at].id.version); }
    return r;
}
/* Task 607: the installed member a delta patches, in the active release. */
static const struct member *
delta_base(const struct registry *old, const struct release *r, const unsigned char *base, const struct release **from)
{
    int at = package_find(old, r->id.name);
    if (at < 0) { return NULL; }
    *from = &old->apps[at];
    for (unsigned i = 0; i < (*from)->file_count; ++i) {
        if (crypto_equal((*from)->files[i].digest, base, 32)) { return &(*from)->files[i]; }
    }
    return NULL;
}

/* Rebuild a delta member against the active base, then check its digest and,
 * for main.elf, that it loads. The caller frees *out. */
static enum fs_result rebuild(
    const struct registry *old, const struct release *r, const struct bundle *bundle, unsigned i, unsigned char **out)
{
    const struct release *from = NULL;
    const struct member *base = delta_base(old, r, bundle->base[i], &from);
    if (!base) {
        console_write("Package delta base missing for ");
        console_write(r->id.name);
        console_write("; install the full release first.\n");
        return FS_NOT_FOUND;
    }
    char path[RAMFS_PATH_MAX];
    package_member_path(path, from, base->name);
    unsigned char *old_bytes = base->bytes ? kmalloc(base->bytes) : NULL, *made = kmalloc(r->files[i].bytes + 1);
    size_t got = 0;
    enum fs_result result = (base->bytes && !old_bytes) || !made ? FS_NO_SPACE : FS_OK;
    unsigned char hash[32];
    if (result == FS_OK && base->bytes) { result = vfs_read(path, 0, old_bytes, base->bytes, &got); }
    if (result == FS_OK && got == base->bytes) {
        package_digest(old_bytes, base->bytes, hash);
        if (!crypto_equal(hash, base->digest, 32) ||
            !package_delta_apply(
                old_bytes, base->bytes, bundle->payload[i], bundle->payload_bytes[i], made, r->files[i].bytes)) {
            result = FS_CORRUPT;
        }
    } else if (result == FS_OK) {
        result = FS_CORRUPT;
    }
    if (result == FS_OK) {
        package_digest(made, r->files[i].bytes, hash);
        struct app_image_plan image;
        if (!crypto_equal(hash, r->files[i].digest, 32) ||
            (package_same(r->files[i].name, "main.elf") &&
             app_elf_plan(made, r->files[i].bytes, &image) != APP_ELF_OK)) {
            result = FS_CORRUPT;
        }
    }
    if (old_bytes) { (void)kfree(old_bytes); }
    if (result != FS_OK) {
        if (made) { (void)kfree(made); }
        return result;
    }
    *out = made;
    return FS_OK;
}

static enum fs_result stage(const struct release *r, const struct bundle *bundle, const struct registry *old)
{
    enum fs_result result = clear_slot(r->id.name, r->slot);
    if (result != FS_OK) { return result; }
    char path[RAMFS_PATH_MAX];
    package_application_dir(path, r->id.name, r->slot);
    result = vfs_mkdir(path);
    if (result != FS_OK) { return result; }
    package_set_private_mode(path, 0700);
    for (unsigned i = 0; i < r->file_count; ++i) {
        unsigned char *rebuilt = NULL;
        if (bundle->delta[i] && (result = rebuild(old, r, bundle, i, &rebuilt)) != FS_OK) { return result; }
        package_member_path(path, r, r->files[i].name);
        result = vfs_write(path, rebuilt ? rebuilt : bundle->payload[i], r->files[i].bytes);
        if (rebuilt) { (void)kfree(rebuilt); }
        if (result != FS_OK) { return result; }
        package_set_private_mode(path, package_same(r->files[i].name, "main.elf") ? 0700 : 0600);
    }
    return package_verify_release(r);
}
static enum fs_result plan_catalog(
    const struct catalog *repo, const struct identity *requested, struct plan *plan, struct registry *old,
    struct registry *next)
{
    enum fs_result result = package_load_registry(old);
    if (result != FS_OK) { return result; }
    result = select_release(repo, old, requested, plan);
    if (result != FS_OK) { return result; }
    *next = *old;
    for (unsigned i = 0; i < plan->count; ++i) {
        const struct selection *s = &plan->selected[i];
        if (!s->bundle) {
            result = package_verify_release(s->release);
            if (result != FS_OK) { return result; }
            continue;
        }
        /* Task 607: a delta needs its base installed; check before staging. */
        for (unsigned f = 0; f < s->release->file_count; ++f) {
            const struct release *from;
            if (s->bundle->delta[f] && !delta_base(old, s->release, s->bundle->base[f], &from)) {
                console_write("Package delta base missing for ");
                console_write(s->release->id.name);
                console_write("; install the full release first.\n");
                return FS_NOT_FOUND;
            }
        }
        int at = package_find(old, s->release->id.name);
        if (at < 0) {
            for (at = 0; at < ACTIVE && next->apps[at].slot; ++at) {}
            if (at == ACTIVE) { return FS_NO_NODES; }
        }
        next->apps[at] = *s->release;
        next->apps[at].slot = old->apps[at].slot == 1 ? 2 : 1;
        next->origins[at] = repo->origin;
    }
    return package_dependencies(next) ? FS_OK : FS_BUSY;
}
static enum fs_result install_plan(const struct plan *plan, const struct registry *next, const struct registry *old)
{
    enum fs_result result = FS_OK;
    bool changed = false;
    for (unsigned i = 0; i < plan->count; ++i) { changed |= plan->selected[i].bundle != NULL; }
    if (!changed) { return FS_OK; }
    size_t limit = vfs_write_limit("/data/.pkg");
    for (unsigned i = 0; i < plan->count; ++i) {
        const struct selection *s = &plan->selected[i];
        if (!s->bundle) { continue; }
        const struct release *release = &next->apps[package_find(next, s->release->id.name)];
        for (unsigned f = 0; f < release->file_count; ++f) {
            if (release->files[f].bytes > limit) { return FS_FILE_TOO_LARGE; }
        }
        char directory[RAMFS_PATH_MAX];
        package_application_dir(directory, release->id.name, release->slot);
        if (package_slot_busy(directory)) { return FS_BUSY; }
    }
    result = vfs_mkdir(package_root);
    if (result != FS_OK && result != FS_EXISTS) { return result; }
    package_set_private_mode(package_root, 0700);
    for (unsigned i = 0; i < plan->ordered; ++i) {
        const struct selection *s = &plan->selected[plan->order[i]];
        if (!s->bundle) { continue; }
        result = stage(&next->apps[package_find(next, s->release->id.name)], s->bundle, old);
        if (result != FS_OK) { return result; }
    }
    struct rollback_table rb;
    bool rb_exists = false, rb_changed = false;
    if (package_load_rollback(&rb, &rb_exists) != FS_OK) {
        rb = (struct rollback_table){.magic = {'O', 'U', 'R', 'O', 'S', 'R', 'B', '1'}};
        rb_exists = false;
    }
    for (unsigned i = 0; i < ACTIVE; ++i) {
        if (next->apps[i].slot && old->apps[i].slot && package_same(old->apps[i].id.name, next->apps[i].id.name) &&
            old->apps[i].slot != next->apps[i].slot) {
            rb.prev[i] = old->apps[i];
            rb.origins[i] = old->origins[i];
            rb_changed = true;
        } else if (rb.prev[i].slot &&
                   (!next->apps[i].slot || !package_same(rb.prev[i].id.name, next->apps[i].id.name))) {
            rb.prev[i] = (struct release){0};
            rb.origins[i] = (struct provenance){0};
            rb_changed = true;
        }
    }
    /* The active index remains authoritative until the atomic rename. */
    result = vfs_data_sync();
    if (result != FS_OK) { return result; }
    if (package_checkpoint(1)) { return FS_AGAIN; }
    result = vfs_write(next_index, next, sizeof(*next));
    if (result != FS_OK) { return result; }
    package_set_private_mode(next_index, 0600);
    result = vfs_data_sync();
    if (result != FS_OK) { return result; }
    if (package_checkpoint(2)) { return FS_AGAIN; }
    result = vfs_publish("/", next_index, package_index_path);
    if (result != FS_OK) { return result; }
    result = vfs_data_sync();
    if (result == FS_OK && rb_changed) { result = package_save_rollback(&rb); }
    if (result == FS_OK && package_checkpoint(3)) { return FS_AGAIN; }
    if (result == FS_OK) {
        uint64_t reclaimed = 0;
        if (cleanup_unused(&reclaimed, NULL, NULL) == FS_OK && reclaimed) {
            console_write("Reclaimed ");
            console_u64(reclaimed);
            console_write(" bytes from inactive package payloads.\n");
        }
    }
    return result;
}
enum catalog_action { CATALOG_LIST, CATALOG_REFRESH, CATALOG_PLAN, CATALOG_IMPORT, CATALOG_INSTALL };
struct package_query {
    unsigned index;
    struct uos_pkg_report *out;
    const unsigned char *expected;
};
static void report_row(struct uos_pkg_row *row, const struct identity *id, bool stage)
{
    package_append(row->name, id->name);
    package_append(row->version, id->version);
    row->stage = stage;
}

static enum fs_result open_catalog_and_run(
    const char *source, const char *index, const struct identity *requested, enum catalog_action action,
    const struct block_device *rescue_disk, struct package_query *query)
{
    unsigned trusted_keys = 0;
    enum fs_result result = package_trust_info(NULL, &trusted_keys, NULL);
    if (result != FS_OK) { return result; }
    if (!trusted_keys && !package_trust_builtin_count()) { return FS_ACCESS; }
    uint32_t bytes = 0;
    vfs_package_edit(true);
    result = vfs_file_size(source, &bytes);
    vfs_package_edit(false);
    if (result != FS_OK) { return result; }
    if (bytes < 18 || bytes > MAX_REPOSITORY) { return FS_FILE_TOO_LARGE; }
    uint64_t physical;
    unsigned pages = (bytes + 4095) / 4096;
    if (!page_alloc_run(pages, &physical)) { return FS_NO_MEMORY; }
    if (!mmu_dma_buffer(physical, (size_t)pages * 4096)) {
        result = FS_NO_MEMORY;
        goto release;
    }
    unsigned char *raw = (void *)(uintptr_t)physical;
    size_t read = 0;
    vfs_package_edit(true);
    result = vfs_read(source, 0, raw, bytes, &read);
    vfs_package_edit(false);
    if (result == FS_OK) {
        struct catalog *repo = kmalloc(sizeof(*repo));
        unsigned char *decoded = NULL;
        size_t catalog_bytes = bytes;
        const unsigned char *catalog = raw;
        if (!repo) {
            result = FS_NO_MEMORY;
        } else {
            unsigned char *rp = (void *)repo;
            for (size_t z = 0; z < sizeof(*repo); ++z) { rp[z] = 0; }
        }
        if (result == FS_OK && read != bytes) { result = FS_IO; }
        struct fresh_record new_fresh = {0};
        if (result == FS_OK && index) { result = package_verify_index(index, raw, bytes, &new_fresh); }
        if (result == FS_OK && !index && package_same(source, catalog_path)) {
            struct fresh_record current;
            result = package_read_fresh(&current);
            if (result == FS_OK && current.sequence) {
                unsigned char hash[32];
                package_digest(raw, bytes, hash);
                if (!crypto_equal(hash, current.catalog, 32)) { result = FS_ACCESS; }
                if (action == CATALOG_PLAN || action == CATALOG_INSTALL) {
                    struct utc_sample now;
                    if (system_utc(&now) != UTC_OK || now.seconds >= current.expires) { result = FS_ACCESS; }
                }
            }
        }
        if (result == FS_OK && raw[0] == 0x1f && raw[1] == 0x8b) {
            decoded = kmalloc(MAX_REPOSITORY);
            if (!decoded) {
                result = FS_NO_MEMORY;
            } else if (!gzip_unpack(raw, bytes, decoded, MAX_REPOSITORY, &catalog_bytes)) {
                result = FS_CORRUPT;
            } else {
                catalog = decoded;
            }
        }
        if (result == FS_OK && !package_verified_catalog(catalog, catalog_bytes, repo)) { result = FS_CORRUPT; }
        struct registry old, next;
        struct plan plan = {0};
        if (result == FS_OK && (action == CATALOG_IMPORT || rescue_disk)) {
            /* An offline bundle must be complete even on a fresh system. */
            old = (struct registry){0};
            result = select_release(repo, &old, requested, &plan);
            plan = (struct plan){0};
        }
        if (result == FS_OK && requested) {
            vfs_package_edit(true);
            result = plan_catalog(repo, requested, &plan, &old, &next);
            vfs_package_edit(false);
        }
        if (result == FS_OK && requested && (action == CATALOG_PLAN || action == CATALOG_INSTALL)) {
            for (unsigned i = 0; i < plan.ordered && result == FS_OK; ++i) {
                const struct selection *node = &plan.selected[plan.order[i]];
                if (node->bundle) { result = package_check_bundle_compat(node->bundle); }
            }
        }
        if (result == FS_OK && new_fresh.sequence &&
            (action == CATALOG_REFRESH || action == CATALOG_IMPORT || action == CATALOG_INSTALL)) {
            result = package_save_fresh(&new_fresh);
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
            if (result == FS_OK && freshness_cut) {
                console_write("Freshness cut after durable metadata.\n");
                result = FS_IO;
            }
#endif
        }
        if (result == FS_OK) {
            if (query && action == CATALOG_LIST) {
                unsigned seen = 0, host = package_host_arch();
                result = FS_NOT_FOUND;
                for (unsigned i = 0; i < repo->count; ++i) {
                    const struct bundle *b = &repo->bundles[i];
                    if (b->arch != host && b->arch != PACKAGE_ARCH_ANY) { continue; }
                    bool seen_id = false;
                    for (unsigned j = 0; j < i; ++j) {
                        const struct bundle *prior = &repo->bundles[j];
                        if ((prior->arch == host || prior->arch == PACKAGE_ARCH_ANY) &&
                            package_same_id(&prior->release.id, &b->release.id)) {
                            seen_id = true;
                            break;
                        }
                    }
                    if (seen_id || seen++ < query->index) { continue; }
                    report_row(&query->out->rows[query->out->count++], &b->release.id, false);
                    package_copy(query->out->signer, repo->origin.signer, 32);
                    package_copy(query->out->catalog, repo->origin.catalog, 32);
                    result = FS_OK;
                    if (query->out->count == UOS_PKG_PLAN_ROWS) { break; }
                }
            } else if (query && action == CATALOG_PLAN) {
                unsigned char index_hash[32];
                compute_plan_hashes(&plan, &old, &next, repo, index_hash, query->out->plan);
                package_copy(query->out->signer, repo->origin.signer, 32);
                package_copy(query->out->catalog, repo->origin.catalog, 32);
                query->out->count = plan.ordered;
                for (unsigned i = 0; i < plan.ordered; ++i) {
                    const struct selection *node = &plan.selected[plan.order[i]];
                    report_row(&query->out->rows[i], &node->release->id, node->bundle != NULL);
                    if (node->bundle) { query->out->stage_bytes += package_release_total_bytes(node->release); }
                }
            } else if (action == CATALOG_LIST) {
                for (unsigned i = 0; i < repo->count; ++i) {
                    const struct bundle *b = &repo->bundles[i];
                    const char *arch = package_arch_name(b->arch);
                    console_write(b->release.id.name);
                    console_write(" ");
                    console_write(b->release.id.version);
                    console_write(" ");
                    console_write(arch ? arch : "unknown");
                    console_write("\n");
                }
            } else if (action == CATALOG_PLAN) {
                unsigned char index_hash[32], plan_id[32];
                compute_plan_hashes(&plan, &old, &next, repo, index_hash, plan_id);
                console_write("plan_id=");
                package_print_short_hash(plan_id);
                console_write("\n");
                uint64_t total_stage = 0;
                int64_t total_delta = 0;
                vfs_package_edit(true);
                for (unsigned i = 0; i < plan.ordered; ++i) {
                    const struct selection *node = &plan.selected[plan.order[i]];
                    console_write(node->bundle ? "stage " : "retain ");
                    console_write(node->release->id.name);
                    console_write(" ");
                    console_write(node->release->id.version);
                    console_write("\n");
                    if (node->bundle) {
                        int old_at = package_find(&old, node->release->id.name);
                        const struct release *old_r = old_at >= 0 ? &old.apps[old_at] : NULL;
                        int next_at = package_find(&next, node->release->id.name);
                        uint64_t nb = package_release_total_bytes(node->release);
                        uint64_t ob = old_r ? package_release_total_bytes(old_r) : 0;
                        int64_t delta = (int64_t)nb - (int64_t)ob;
                        total_stage += nb;
                        total_delta += delta;
                        console_write("detail ");
                        console_write(node->release->id.name);
                        console_write(" was=");
                        console_write(old_r ? old_r->id.version : "none");
                        console_write(" slot=");
                        console_u64(next_at >= 0 ? next.apps[next_at].slot : 0);
                        console_write(" bytes=");
                        console_u64(nb);
                        console_write(" delta=");
                        package_print_signed_delta(delta);
                        console_write("\n");
                        package_preview_config_changes(old_r, node->bundle);
                    }
                }
                vfs_package_edit(false);
                console_write("space stage_bytes=");
                console_u64(total_stage);
                console_write(" delta_bytes=");
                package_print_signed_delta(total_delta);
                console_write("\n");
                last_plan.valid = true;
                last_plan.target = *requested;
                package_copy(last_plan.plan_id, plan_id, 32);
                package_copy(last_plan.catalog_hash, repo->origin.catalog, 32);
                package_copy(last_plan.index_hash, index_hash, 32);
                console_write("Package plan verified.\n");
            } else if (action == CATALOG_REFRESH || action == CATALOG_IMPORT) {
                result = package_data_writable_volume(NULL);
                if (result == FS_OK) {
                    vfs_package_edit(true);
                    result = vfs_mkdir(package_root);
                    if (result == FS_OK || result == FS_EXISTS) {
                        package_set_private_mode(package_root, 0700);
                        static const char pending[] = "/data/.pkg/catalog.next";
                        result = vfs_write(pending, raw, bytes);
                        if (result == FS_OK) {
                            package_set_private_mode(pending, 0600);
                            result = vfs_data_sync();
                        }
                        if (result == FS_OK) { result = vfs_publish("/", pending, catalog_path); }
                        if (result == FS_OK) { result = vfs_data_sync(); }
                    }
                    vfs_package_edit(false);
                }
                if (result == FS_OK) {
                    console_write(
                        action == CATALOG_IMPORT ? "Offline bundle imported: " : "Repository catalog refreshed: ");
                    console_u64(repo->count);
                    console_write(" release(s).\n");
                }
            } else {
                unsigned char index_hash[32], plan_id[32];
                compute_plan_hashes(&plan, &old, &next, repo, index_hash, plan_id);
                if (last_plan.valid && package_same_id(&last_plan.target, requested)) {
                    if (crypto_equal(plan_id, last_plan.plan_id, 32)) {
                        console_write("Plan matches preview ");
                        package_print_short_hash(plan_id);
                        console_write(".\n");
                    } else {
                        const char *why = !crypto_equal(index_hash, last_plan.index_hash, 32)
                            ? "installed packages changed"
                            : !crypto_equal(repo->origin.catalog, last_plan.catalog_hash, 32) ? "catalog changed"
                                                                                              : "selection changed";
                        console_write("Plan recalculated: ");
                        console_write(why);
                        console_write(" (");
                        package_print_short_hash(last_plan.plan_id);
                        console_write(" -> ");
                        package_print_short_hash(plan_id);
                        console_write(").\n");
                    }
                }
                if (query && !crypto_equal(plan_id, query->expected, 32)) {
                    result = FS_AGAIN;
                } else {
                    result = rescue_disk ? vfs_data_rescue_enable(rescue_disk) : package_data_writable_volume(NULL);
                }
                if (result == FS_OK) {
                    vfs_package_edit(true);
                    result = install_plan(&plan, &next, &old);
                    vfs_package_edit(false);
                    if (rescue_disk) { vfs_data_rescue_disable(); }
                    if (result == FS_OK) { last_plan.valid = false; }
                }
            }
        }
        if (decoded && !kfree(decoded)) { result = FS_IO; }
        if (repo && !kfree(repo)) { result = FS_IO; }
    }
    crypto_wipe(raw, bytes);
release:
    for (unsigned i = 0; i < pages; ++i) {
        if (!page_free(physical + (uint64_t)i * 4096)) { result = FS_IO; }
    }
    return result;
}
static enum fs_result install(const char *source, const char *index, const struct identity *requested)
{ return open_catalog_and_run(source, index, requested, CATALOG_INSTALL, NULL, NULL); }

static enum fs_result remove_package(const char *name);
enum fs_result package_refresh_file(const char *source, const char *index)
{ return open_catalog_and_run(source, index, NULL, CATALOG_REFRESH, NULL, NULL); }
enum fs_result package_install_release(const char *source, const char *index, const char *name, const char *version)
{
    enum fs_result r = package_data_writable_volume(NULL);
    if (r != FS_OK) { return r; }
    if (!name || package_same(name, "@catalog")) { return install(source, index, NULL); }
    if (!version || !package_label(name, NAMES, false) || !package_label(version, VERSIONS, true)) {
        return FS_INVALID_PATH;
    }
    struct identity id = {0};
    package_append(id.name, name);
    package_append(id.version, version);
    return install(source, index, &id);
}
enum fs_result package_remove_release(const char *name)
{
    if (!name || !package_label(name, NAMES, false)) { return FS_INVALID_PATH; }
    enum fs_result r = package_data_writable_volume(NULL);
    if (r != FS_OK) { return r; }
    vfs_package_edit(true);
    r = remove_package(name);
    if (r == FS_OK) { (void)vfs_data_sync(); }
    vfs_package_edit(false);
    return r;
}

enum fs_result package_ui(
    unsigned op, unsigned index, const char *name, const char *version, const unsigned char expected[32],
    struct uos_pkg_report *out)
{
    _Static_assert((int)UOS_PKG_PLAN_ROWS == (int)ACTIVE, "package plan report limit");
    struct package_query query = {index, out, expected};
    if (op == UOS_REL_PKG_AVAILABLE) {
        return open_catalog_and_run(catalog_path, NULL, NULL, CATALOG_LIST, NULL, &query);
    }
    if (op == UOS_REL_PKG_INSTALLED) {
        struct registry registry;
        vfs_package_edit(true);
        enum fs_result r = package_load_registry(&registry);
        vfs_package_edit(false);
        if (r != FS_OK) { return r; }
        for (unsigned i = 0; i < ACTIVE; ++i) {
            const struct release *app = &registry.apps[i];
            if (!app->id.name[0]) { continue; }
            if (*name) {
                if (!package_same(app->id.name, name)) { continue; }
                if (!package_same(app->id.version, version)) { return FS_AGAIN; }
            } else if (index) {
                --index;
                continue;
            }
            out->count = 1;
            report_row(out->rows, &app->id, false);
            if (*name) {
                for (unsigned j = 0; j < app->dep_count && out->count < UOS_PKG_PLAN_ROWS; ++j) {
                    report_row(&out->rows[out->count++], &app->deps[j], false);
                }
            }
            package_copy(out->signer, registry.origins[i].signer, 32);
            package_copy(out->catalog, registry.origins[i].catalog, 32);
            return FS_OK;
        }
        return FS_NOT_FOUND;
    }
    if (!package_label(name, NAMES, false)) { return FS_INVALID_PATH; }
    if (!package_label(version, VERSIONS, true)) { return FS_INVALID_PATH; }
    if (op == UOS_REL_PKG_REMOVE || op == UOS_REL_PKG_ROLLBACK) {
        struct registry registry;
        vfs_package_edit(true);
        enum fs_result r = package_load_registry(&registry);
        vfs_package_edit(false);
        if (r != FS_OK) { return r; }
        int installed = package_find(&registry, name);
        if (installed < 0 || !package_same(registry.apps[installed].id.version, version)) { return FS_AGAIN; }
        if (op == UOS_REL_PKG_REMOVE) { return package_remove_release(name); }
        char prior[VERSIONS];
        r = package_data_writable_volume(NULL);
        if (r == FS_OK) {
            vfs_package_edit(true);
            r = rollback_package(name, prior);
            vfs_package_edit(false);
        }
        return r;
    }
    struct identity id = {0};
    package_append(id.name, name);
    package_append(id.version, version);
    return open_catalog_and_run(
        catalog_path, NULL, &id, op == UOS_REL_PKG_PREVIEW ? CATALOG_PLAN : CATALOG_INSTALL, NULL, &query);
}

static enum fs_result remove_package(const char *name)
{
    char slot_path[RAMFS_PATH_MAX];
    for (unsigned slot = 1; slot <= 2; ++slot) {
        package_application_dir(slot_path, name, slot);
        if (package_slot_busy(slot_path)) { return FS_BUSY; }
    }
    struct registry state;
    enum fs_result result = package_load_registry(&state);
    if (result != FS_OK) { return result; }
    int at = package_find(&state, name);
    if (at >= 0) {
        state.apps[at] = (struct release){0};
        state.origins[at] = (struct provenance){0};
        if (!package_dependencies(&state)) { return FS_BUSY; }
        result = vfs_write(package_index_path, &state, sizeof(state));
        if (result != FS_OK) { return result; }
        struct rollback_table rb;
        bool rb_exists = false;
        if (package_load_rollback(&rb, &rb_exists) == FS_OK && rb_exists && rb.prev[at].slot) {
            rb.prev[at] = (struct release){0};
            rb.origins[at] = (struct provenance){0};
            (void)package_save_rollback(&rb);
        }
    }
    result = clear_slot(name, 1);
    return result == FS_OK ? clear_slot(name, 2) : result;
}
static enum fs_result
start(const char *name, const struct process_service_limits *limits, const struct app_args *options)
{
    struct registry state;
    enum fs_result result = package_load_registry(&state);
    if (result != FS_OK) { return result; }
    int at = package_find(&state, name);
    if (at < 0) { return FS_NOT_FOUND; }
    const struct release *r = &state.apps[at];
    bool has_program = false;
    bool sandboxed = false;
    for (unsigned i = 0; i < r->file_count; ++i) {
        has_program |= package_same(r->files[i].name, "main.elf");
        sandboxed |= package_same(r->files[i].name, "sandbox.bin");
    }
    if (!has_program) { return FS_UNSUPPORTED; }
    for (unsigned i = 0; i < ACTIVE; ++i) {
        if (!state.apps[i].slot) { continue; }
        result = package_verify_release(&state.apps[i]);
        if (result != FS_OK) { return result; }
    }
    result = package_check_release_compat(r);
    if (result != FS_OK) { return result; }
    struct app_args args = {.count = 1};
    package_member_path(args.bytes, r, "main.elf");
    args.used = (unsigned)package_length(args.bytes) + 1;
    struct process_service_limits confined;
    if (sandboxed) {
        if (!limits || !limits->uid) { return FS_ACCESS; }
        unsigned char raw[PACKAGE_SANDBOX_BYTES + 1];
        char policy[RAMFS_PATH_MAX];
        size_t got;
        package_member_path(policy, r, "sandbox.bin");
        if (vfs_read(policy, 0, raw, sizeof(raw), &got) != FS_OK || !package_sandbox_valid(raw, got)) {
            return FS_CORRUPT;
        }
        confined = *limits;
        confined.permissions &= package_u32_le(raw + 8) & ~(UOS_ALLOW_FD_PASS | UOS_ALLOW_SPAWN);
        package_copy(confined.sandbox_root, raw + 12, sizeof(confined.sandbox_root));
        package_copy(confined.sandbox_peer, raw + 108, 4);
        confined.sandbox_port = (uint16_t)(raw[112] | raw[113] << 8);
        confined.sandbox_interface = raw[114];
        limits = &confined;
    }
    if (!limits) { return process_exec(&args) == 0 ? FS_OK : FS_IO; }
    for (unsigned i = 5; i < options->count; ++i) {
        const char *arg = options->bytes + options->offset[i];
        size_t bytes = package_length(arg) + 1;
        if (bytes > sizeof(args.bytes) - args.used) { return FS_PATH_TOO_LONG; }
        args.offset[args.count++] = args.used;
        package_copy(args.bytes + args.used, arg, bytes);
        args.used += (unsigned)bytes;
    }
    return process_service_start_limited(&args, name, NULL, limits) ? FS_OK : FS_IO;
}
static bool package_command_impl(const char *verb, const char *arguments, const struct block_device *rescue_disk)
{
    bool trust = package_same(verb, "pkgtrust"), apply = package_same(verb, "pkginstall"),
         list = package_same(verb, "pkglist");
    bool run = package_same(verb, "pkgstart"), remove = package_same(verb, "pkgremove"),
         path = package_same(verb, "pkgpath");
    bool refresh = package_same(verb, "pkgrefresh"), rotate = package_same(verb, "pkgrotate");
    bool service = package_same(verb, "pkgservice");
    bool plan = package_same(verb, "pkgplan"), import = package_same(verb, "pkgimport");
    bool info = package_same(verb, "pkginfo"), verify = package_same(verb, "pkgverify");
    bool rollback = package_same(verb, "pkgrollback");
    while (*arguments == ' ') { ++arguments; }
    if (package_same(verb, "pkgprune")) {
        if (!*arguments) {
            uint64_t reclaimed = 0;
            unsigned kept_rb = 0, kept_busy = 0;
            enum fs_result r = package_data_writable_volume(NULL);
            if (r == FS_OK) {
                vfs_package_edit(true);
                r = cleanup_unused(&reclaimed, &kept_rb, &kept_busy);
                vfs_package_edit(false);
            }
            if (r == FS_OK) {
                console_write("Package cleanup complete: bytes_reclaimed=");
                console_u64(reclaimed);
                console_write(" kept_rollback=");
                console_u64(kept_rb);
                console_write(" kept_busy=");
                console_u64(kept_busy);
                console_write("\n");
            } else {
                console_write("Package operation failed: ");
                console_write(ramfs_error(r));
                console_write("\n");
            }
            return true;
        }
        uint64_t reclaimed = 0;
        enum fs_result r =
            package_label(arguments, NAMES, false) ? package_data_writable_volume(NULL) : FS_INVALID_PATH;
        if (r == FS_OK) {
            vfs_package_edit(true);
            r = prune_package(arguments, &reclaimed);
            vfs_package_edit(false);
        }
        if (r == FS_OK) {
            console_write("Inactive package slot reclaimed (bytes_reclaimed=");
            console_u64(reclaimed);
            console_write(").\n");
        } else {
            console_write("Package operation failed: ");
            console_write(ramfs_error(r));
            console_write("\n");
        }
        return true;
    }
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
    if (package_same(verb, "pkgfreshcut")) {
        freshness_cut = true;
        bool handled = package_command("pkgrefresh", arguments);
        freshness_cut = false;
        return handled;
    }
    if (package_same(verb, "pkginstallcut")) {
        if (arguments[0] < '1' || arguments[0] > '3' || arguments[1] != ' ') {
            console_write("Usage: pkginstallcut BOUNDARY REPO NAME VERSION\n");
            return true;
        }
        install_cut = (unsigned)(arguments[0] - '0');
        bool handled = package_command("pkginstall", arguments + 2);
        install_cut = 0;
        return handled;
    }
#endif
    if (!trust && !apply && !list && !run && !remove && !path && !refresh && !rotate && !service && !plan && !import &&
        !info && !verify && !rollback) {
        return false;
    }
    struct app_args args = {0};
    if (*arguments && !app_args_parse(arguments, &args)) { goto usage; }
    if (trust) {
        if (package_trust_command(&args)) { return true; }
        goto usage;
    }
    if (list && args.count == 1) {
        char source[RAMFS_PATH_MAX];
        bool dir = false;
        enum fs_result result = FS_OK;
        if (package_same(args.bytes, "available")) {
            package_append(source, catalog_path);
        } else if (args.bytes[0] != '/') {
            goto usage;
        } else {
            result = vfs_resolve("/", args.bytes, source, &dir);
            if (result == FS_OK && dir) { result = FS_IS_DIR; }
        }
        if (result == FS_OK) { result = open_catalog_and_run(source, NULL, NULL, CATALOG_LIST, NULL, NULL); }
        if (result != FS_OK) {
            console_write("Package operation failed: ");
            console_write(ramfs_error(result));
            console_write("\n");
        }
        return true;
    }
    struct vfs_volume_info volume;
    enum fs_result result = vfs_volume_info("/data", &volume);
    if (result != FS_OK || (volume.version != 5 && volume.version != 7)) {
        console_write("Package installer requires mounted persistent /data.\n");
        return true;
    }
    const char *name = args.bytes;
    if (rotate) {
        bool stage = args.count == 2 && package_same(name, "stage");
        bool status = args.count == 1 && package_same(name, "status");
        if (status || (args.count == 1 && package_same(name, "commit"))) {
            result = package_rotation_staged(!status);
        } else {
            const char *path_arg = stage ? args.bytes + args.offset[1] : args.bytes;
            if ((!stage && args.count != 1) || path_arg[0] != '/') { goto usage; }
            char source[RAMFS_PATH_MAX];
            bool dir = false;
            result = vfs_resolve("/", path_arg, source, &dir);
            if (result == FS_OK && dir) { result = FS_IS_DIR; }
            if (result == FS_OK) { result = stage ? package_rotation_stage(source) : package_rotate_file(source); }
        }
        if (result == FS_OK) {
            if (stage) {
                console_write("Package rotation staged.\n");
            } else if (!status) {
                console_write("Package signing key rotated epoch=");
                console_u64(package_trust_epoch());
                console_write("\n");
            }
            if (!status) { (void)audit_flush(); }
        }
    } else if (refresh) {
        if (args.count != 1 && args.count != 2) { goto usage; }
        if (args.bytes[0] != '/') { goto usage; }
        char source[RAMFS_PATH_MAX], index[RAMFS_PATH_MAX];
        bool dir = false;
        const char *index_path_arg = args.count == 2 ? args.bytes + args.offset[1] : NULL;
        result = vfs_resolve("/", args.bytes, source, &dir);
        if (result == FS_OK && dir) { result = FS_IS_DIR; }
        if (result == FS_OK && index_path_arg) {
            result = vfs_resolve("/", index_path_arg, index, &dir);
            if (result == FS_OK && dir) { result = FS_IS_DIR; }
        }
        if (result == FS_OK) { result = package_refresh_file(source, index_path_arg ? index : NULL); }
    } else if (apply || plan || import) {
        if (args.count != 3 && (args.count != 4 || import || rescue_disk)) { goto usage; }
        name = args.bytes + args.offset[1];
        const char *version = args.bytes + args.offset[2];
        bool cached = !rescue_disk && !import && package_same(args.bytes, "@catalog");
        if (!package_label(name, NAMES, false) || !package_label(version, VERSIONS, true) || !name[0] ||
            (!cached && args.bytes[0] != '/')) {
            goto usage;
        }
        struct identity id = {0};
        package_append(id.name, name);
        package_append(id.version, version);
        char source[RAMFS_PATH_MAX], index[RAMFS_PATH_MAX];
        bool dir = false;
        const char *index_path_arg = args.count == 4 ? args.bytes + args.offset[3] : NULL;
        result = FS_OK;
        if (cached) {
            package_append(source, catalog_path);
        } else {
            result = vfs_resolve("/", args.bytes, source, &dir);
            if (result == FS_OK && dir) { result = FS_IS_DIR; }
        }
        if (result == FS_OK && index_path_arg) {
            result = vfs_resolve("/", index_path_arg, index, &dir);
            if (result == FS_OK && dir) { result = FS_IS_DIR; }
        }
        if (result == FS_OK && rescue_disk) {
            const char *p = source;
            const char *prefix = source[1] == 'b' ? "/boot/" : "/exchange/";
            while (*prefix && *prefix == *p) {
                ++prefix;
                ++p;
            }
            if (*prefix) { result = FS_ACCESS; }
        }
        if (result == FS_OK) {
            enum catalog_action action = plan ? CATALOG_PLAN : import ? CATALOG_IMPORT : CATALOG_INSTALL;
            result = open_catalog_and_run(source, index_path_arg ? index : NULL, &id, action, rescue_disk, NULL);
        }
        if (result == FS_OK && apply) {
            console_write("Package ready ");
            console_write(name);
            console_write(" ");
            console_write(version);
            console_write("\n");
        }
    } else if (info || verify) {
        if (args.count > 1 || (args.count && !package_label(name, NAMES, false))) { goto usage; }
        vfs_package_edit(true);
        result = package_provenance(args.count ? name : NULL, verify);
        vfs_package_edit(false);
        if (verify && result == FS_OK) { console_write("Package verification passed.\n"); }
    } else if (list) {
        if (args.count) { goto usage; }
        struct registry state;
        result = package_load_registry(&state);
        if (result == FS_OK) {
            bool found = false;
            for (unsigned i = 0; i < ACTIVE; ++i) {
                const struct release *r = &state.apps[i];
                if (!r->slot) { continue; }
                found = true;
                console_write(r->id.name);
                console_write(" ");
                console_write(r->id.version);
                console_write("\n");
            }
            if (!found) { console_write("No installed packages.\n"); }
        }
    } else if (service) {
        struct process_service_limits limits = {0};
        if (args.count < 5 || !package_label(name, NAMES, false) ||
            !app_args_uint(args.bytes + args.offset[1], UINT32_MAX, &limits.uid) || !limits.uid ||
            !app_args_uint(args.bytes + args.offset[2], UINT32_MAX, &limits.gid) || !limits.gid ||
            !app_args_uint(args.bytes + args.offset[3], UINT32_MAX, &limits.pages) || !limits.pages ||
            !app_args_uint(args.bytes + args.offset[4], UOS_POLICY_ALL, &limits.permissions)) {
            goto usage;
        }
        result = start(name, &limits, &args);
        if (result == FS_OK) { console_write("Package service started.\n"); }
    } else {
        if (args.count != 1 || !package_label(name, NAMES, false)) { goto usage; }
        if (run) {
            result = start(name, NULL, NULL);
        } else if (rollback) {
            char version[VERSIONS] = {0};
            result = package_data_writable_volume(NULL);
            if (result == FS_OK) {
                vfs_package_edit(true);
                result = rollback_package(name, version);
                vfs_package_edit(false);
            }
            if (result == FS_OK) {
                console_write("Package rolled back ");
                console_write(name);
                console_write(" ");
                console_write(version);
                console_write("\n");
            }
        } else if (path) {
            char out[RAMFS_PATH_MAX];
            result = package_path(name, out);
            if (result == FS_OK) {
                console_write(out);
                console_write("\n");
            }
        } else {
            vfs_package_edit(true);
            result = remove_package(name);
            if (result == FS_OK) { (void)vfs_data_sync(); }
            vfs_package_edit(false);
            if (result == FS_OK) {
                console_write("Package removed ");
                console_write(name);
                console_write("\n");
            }
        }
    }
    if (result != FS_OK) {
        console_write("Package operation failed: ");
        console_write(ramfs_error(result));
        console_write("\n");
    }
    return true;
usage:
    console_write("pkgtrust [list|clear|save|[add|drop] SHA-256] | pkgrotate PATH|stage PATH|status|commit\n");
    console_write(
        "pkgrefresh <repository> [INDEX.SIG|DISCOVER.SIG] | pkginstall <repository|@catalog> <name> <version> [SIG]\n");
    console_write("pkglist [<repository>|available] | pkgpath <name> | pkgstart <name> | pkgremove <name>\n");
    console_write("pkgplan <repository|@catalog> NAME VERSION [SIG] | pkgimport <bundle> NAME VERSION\n");
    console_write("pkginfo [NAME] | pkgverify [NAME] | pkgprune [NAME] | pkgrollback <name>\n");
    console_write("pkgservice NAME UID GID PAGES MASK [arguments]\n");
    return true;
}

bool package_command(const char *verb, const char *arguments) { return package_command_impl(verb, arguments, NULL); }

void package_rescue_install(const char *arguments, const struct block_device *device)
{ (void)package_command_impl("pkginstall", arguments, device); }
