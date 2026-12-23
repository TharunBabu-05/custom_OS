#include "native_dev.h"
#include "compress.h"
#include "sha256.h"
#include "unified_diff.h"
#include "gui_client.h"

enum { PACK_BYTES = 32768, TRACKED = 24, BLOBS = 96, COMMITS = 48, MSG_BYTES = 96, HASH = 32 };
enum { BLOB = 1, STAGE, COMMIT, RECORD_HEADER = 3, BLOB_HEADER = HASH + 3 };
static const unsigned char magic[] = {'U', 'G', 'I', 'T', 1, '\r', '\n', 0};
struct blob {
    const unsigned char *hash, *data;
    uint16_t size, stored;
    bool compressed;
};
struct item {
    const char *path;
    unsigned blob;
};
struct tree {
    struct item item[TRACKED];
    unsigned count;
};
struct commit {
    unsigned char id[HASH];
    const char *message;
    struct tree tree;
};

static unsigned char pack[PACK_BYTES], content[PACK_BYTES], previous[PACK_BYTES], compressed[PACK_BYTES];
static struct tree staged;
static struct blob blobs[BLOBS];
static struct commit commits[COMMITS];
static size_t used, capacity;
static unsigned blob_count, commit_count;
static char repository[] = ".ugit", lock_path[] = ".ugit-lock";

static unsigned get16(const unsigned char *p) { return p[0] | ((unsigned)p[1] << 8); }

static void digest(const void *data, size_t n, unsigned char hash[HASH])
{
    struct sha256 sha;
    sha256_init(&sha);
    sha256_update(&sha, data, n);
    sha256_final(&sha, hash);
}

static void hex_id(const unsigned char hash[HASH], char text[2 * HASH + 1])
{
    static const char hex[] = "0123456789abcdef";
    for (unsigned i = 0; i < HASH; ++i) {
        text[2 * i] = hex[hash[i] >> 4];
        text[2 * i + 1] = hex[hash[i] & 15];
    }
    text[2 * HASH] = 0;
}

static int error(const char *message)
{
    printf("ugit: %s\n", message);
    return 1;
}

static bool path_valid(const char *path)
{
    size_t length = strlen(path);
    if (!length || length >= DEV_PATH || path[0] == '/' || path[length - 1] == '/') { return false; }
    for (const char *part = path; *part;) {
        size_t n = strcspn(part, "/");
        if (!n || n > 31 || part[0] == '.') { return false; }
        for (size_t i = 0; i < n; ++i) {
            unsigned char c = (unsigned char)part[i];
            if (!(isalnum(c) || c == '_' || c == '-' || c == '.')) { return false; }
        }
        part += n;
        if (*part) { ++part; }
    }
    return true;
}

/* The pack only contains relative regular-file paths. Verify every existing
 * component before opening or restoring an item, including the final leaf. */
static int64_t path_status(char *path)
{
    struct uos_file_metadata metadata;
    for (char *p = path; *p; ++p) {
        if (*p != '/') { continue; }
        *p = 0;
        int64_t status = uos_vfs_control(UOS_VFS_LSTAT, path, (uintptr_t)&metadata, 0);
        *p = '/';
        if (status || (metadata.mode & 0170000) != 0040000) { return UOS_ERROR; }
    }
    int64_t status = uos_vfs_control(UOS_VFS_LSTAT, path, (uintptr_t)&metadata, 0);
    if (!status && (metadata.mode & 0170000) != 0100000) { return UOS_ERROR; }
    return status;
}

static bool decode(const struct blob *blob, unsigned char *output)
{
    size_t size = blob->size;
    if (blob->compressed) {
        if (!lz4_unpack(blob->data, blob->stored, output, PACK_BYTES, &size) || size != blob->size) { return false; }
    } else {
        memcpy(output, blob->data, size);
    }
    unsigned char hash[HASH];
    digest(output, size, hash);
    return !memcmp(hash, blob->hash, HASH);
}

static bool read_blob(const unsigned char *p, size_t length)
{
    if (blob_count == BLOBS || length < BLOB_HEADER || p[HASH + 2] > 1) { return false; }
    struct blob b = {p, p + BLOB_HEADER, (uint16_t)get16(p + HASH), (uint16_t)(length - BLOB_HEADER), p[HASH + 2] != 0};
    if (b.size > PACK_BYTES || (!b.compressed && b.size != b.stored) || !decode(&b, content)) { return false; }
    blobs[blob_count++] = b;
    return true;
}

static int position(const struct tree *tree, const char *path)
{
    for (unsigned i = 0; i < tree->count; ++i) {
        if (!strcmp(tree->item[i].path, path)) { return (int)i; }
    }
    return -1;
}

static bool stage(const char *path, unsigned blob)
{
    int old = position(&staged, path);
    if (old >= 0) {
        if (blob) {
            staged.item[old].blob = blob;
        } else {
            --staged.count;
            memmove(staged.item + old, staged.item + old + 1, (staged.count - (unsigned)old) * sizeof(*staged.item));
        }
        return true;
    }
    if (!blob || staged.count == TRACKED) { return false; }
    unsigned at = staged.count++;
    while (at && strcmp(staged.item[at - 1].path, path) > 0) {
        staged.item[at] = staged.item[at - 1];
        --at;
    }
    staged.item[at] = (struct item){path, blob};
    return true;
}

static bool read_stage(const unsigned char *p, size_t n)
{
    if (n < 4 || get16(p) > blob_count || p[n - 1] || memchr(p + 2, 0, n - 3) || !path_valid((const char *)p + 2)) {
        return false;
    }
    return stage((const char *)p + 2, get16(p));
}

static void commit_hash(const char *message, unsigned char output[HASH])
{
    struct sha256 sha;
    static const unsigned char zero[HASH] = {0};
    sha256_init(&sha);
    sha256_update(&sha, magic, sizeof(magic));
    sha256_update(&sha, commit_count ? commits[commit_count - 1].id : zero, HASH);
    sha256_update(&sha, message, strlen(message) + 1);
    for (unsigned i = 0; i < staged.count; ++i) {
        const struct item *item = &staged.item[i];
        sha256_update(&sha, item->path, strlen(item->path) + 1);
        sha256_update(&sha, blobs[item->blob - 1].hash, HASH);
    }
    sha256_final(&sha, output);
}

static bool read_commit(const unsigned char *p, size_t n)
{
    if (commit_count == COMMITS || n < HASH + 2 || n > HASH + MSG_BYTES || p[n - 1] ||
        memchr(p + HASH, 0, n - HASH - 1)) {
        return false;
    }
    struct commit *c = &commits[commit_count];
    c->message = (const char *)p + HASH;
    commit_hash(c->message, c->id);
    if (memcmp(c->id, p, HASH)) { return false; }
    c->tree = staged;
    ++commit_count;
    return true;
}

static bool load_pack(void)
{
    if (path_status(repository) || !dev_read(repository, pack, capacity, &used) || used < sizeof(magic) ||
        memcmp(pack, magic, sizeof(magic))) {
        return false;
    }
    for (size_t at = sizeof(magic); at < used;) {
        if (used - at < RECORD_HEADER) { return false; }
        unsigned type = pack[at], n = get16(pack + at + 1);
        at += RECORD_HEADER;
        if (n > used - at) { return false; }
        if (!(type == BLOB        ? read_blob(pack + at, n)
                  : type == STAGE ? read_stage(pack + at, n)
                                  : type == COMMIT && read_commit(pack + at, n))) {
            return false;
        }
        at += n;
    }
    return true;
}

static unsigned char *append_record(unsigned tag, size_t length)
{
    if (length + RECORD_HEADER > capacity - used) { return NULL; }
    unsigned char *p = pack + used;
    *p = (unsigned char)tag;
    dev_le(p + 1, length, 2);
    used += length + RECORD_HEADER;
    return p + RECORD_HEADER;
}

static bool save(void) { return uos_replace(repository, pack, used) == (int64_t)used; }

static unsigned store_blob(size_t size)
{
    unsigned char hash[HASH];
    digest(content, size, hash);
    for (unsigned i = 0; i < blob_count; ++i) {
        if (!memcmp(hash, blobs[i].hash, HASH)) { return i + 1; }
    }
    size_t packed;
    bool smaller = size && lz4_pack(content, size, compressed, sizeof(compressed), &packed) && packed < size;
    size_t n = smaller ? packed : size;
    unsigned char *p = blob_count < BLOBS ? append_record(BLOB, BLOB_HEADER + n) : NULL;
    if (!p) { return 0; }
    memcpy(p, hash, HASH);
    dev_le(p + HASH, size, 2);
    p[HASH + 2] = smaller;
    memcpy(p + BLOB_HEADER, smaller ? compressed : content, n);
    return blob_count + 1;
}

static int add(char *path, bool removal)
{
    if (!path_valid(path)) { return error("use a relative file path inside the repository"); }
    unsigned blob = 0;
    if (removal) {
        if (position(&staged, path) < 0) { return error("file is not tracked"); }
    } else {
        size_t size;
        if (path_status(path) || !dev_read(path, content, sizeof(content), &size)) { return error("cannot read file"); }
        blob = store_blob(size);
        if (!blob) { return error("repository is full"); }
    }
    int old = position(&staged, path);
    if (old >= 0 && staged.item[old].blob == blob) { return 0; }
    if (old < 0 && staged.count == TRACKED) { return error("tracked file limit reached"); }
    size_t n = strlen(path) + 1;
    unsigned char *p = append_record(STAGE, n + 2);
    if (!p) { return error("repository is full"); }
    dev_le(p, blob, 2);
    memcpy(p + 2, path, n);
    if (!save()) { return error("could not update index"); }
    printf("staged %s\n", path);
    return 0;
}

static unsigned file_blob(const struct tree *tree, const char *path)
{
    int i = tree ? position(tree, path) : -1;
    return i < 0 ? 0 : tree->item[i].blob;
}

static const struct tree *tip(void) { return commit_count ? &commits[commit_count - 1].tree : NULL; }

static bool same_tree(const struct tree *a, const struct tree *b)
{
    if (!a) { return b->count == 0; }
    if (a->count != b->count) { return false; }
    for (unsigned i = 0; i < a->count; ++i) {
        if (a->item[i].blob != b->item[i].blob || strcmp(a->item[i].path, b->item[i].path)) { return false; }
    }
    return true;
}

static int commit(const char *message)
{
    if (same_tree(tip(), &staged)) { return error("no staged changes"); }
    size_t n = strlen(message) + 1;
    unsigned char *p = commit_count < COMMITS ? append_record(COMMIT, HASH + n) : NULL;
    if (!p) { return error("repository is full"); }
    commit_hash(message, p);
    memcpy(p + HASH, message, n);
    if (!save()) { return error("could not commit"); }
    char id[2 * HASH + 1];
    hex_id(p, id);
    printf("commit %s %s\n", id, message);
    return 0;
}

static const struct tree *revision(const char *name)
{
    if (!strcmp(name, "HEAD")) { return tip(); }
    size_t n = strlen(name);
    if (n < 4 || n > 2 * HASH) { return NULL; }
    const struct tree *found = NULL;
    for (unsigned i = 0; i < commit_count; ++i) {
        char id[2 * HASH + 1];
        hex_id(commits[i].id, id);
        if (!memcmp(name, id, n)) {
            if (found) { return NULL; }
            found = &commits[i].tree;
        }
    }
    return found;
}

static size_t line_end(const unsigned char *data, size_t bytes, size_t at)
{
    while (at < bytes && data[at] != '\n') { ++at; }
    return at;
}

static size_t line_at(const unsigned char *data, size_t bytes, unsigned row)
{
    size_t at = 0;
    while (row-- && at < bytes) {
        at = line_end(data, bytes, at);
        if (at < bytes) { ++at; }
    }
    return at;
}

static void
diff_column(uint16_t *pixels, unsigned y, const unsigned char *line, size_t bytes, unsigned offset, uint16_t ink)
{
    char text[9];
    size_t n = 0;
    while (offset < bytes && n < sizeof(text) - 1) {
        unsigned ch = line[offset++];
        text[n++] = (ch >= 32 && ch < 127) ? (char)ch : '.';
    }
    text[n] = 0;
    ui_text565(pixels, GUI_WIDTH / 2, GUI_HEIGHT, GUI_WIDTH, 0, y, text, ink, 8);
}

static int gui_diff(size_t old_size, size_t new_size)
{
    struct gui_client window;
    if (!gui_open(&window, "Version diff")) { return error("cannot connect to OurGUI"); }
    unsigned row = 0, column = 0;
    bool ok = true, shown = false;
    while (ok) {
        memset(window.pixels, 0, GUI_BYTES);
        gui_text_scaled(window.pixels, 0, 0, "Index", 0x07ff, 8);
        gui_text_scaled(window.pixels, GUI_WIDTH / 2, 0, "Work", 0x07ff, 8);
        for (unsigned i = 0; i < 3; ++i) {
            size_t a = line_at(previous, old_size, row + i), b = line_at(content, new_size, row + i);
            size_t an = line_end(previous, old_size, a) - a, bn = line_end(content, new_size, b) - b;
            bool same = an == bn && !memcmp(previous + a, content + b, an);
            unsigned y = 8 + i * 8;
            diff_column(window.pixels, y, previous + a, an, column, same ? 0xffff : 0xfaaa);
            diff_column(window.pixels + GUI_WIDTH / 2, y, content + b, bn, column, same ? 0xffff : 0x7fe8);
        }
        ok = gui_present(&window, (struct ui_rect){0, 0, GUI_WIDTH, GUI_HEIGHT});
        if (!ok) { break; }
        if (!shown) {
            uos_puts("ugit: diff window displayed\n");
            shown = true;
        }
        struct canvas_input input;
        while (!gui_next(&window, &input, 200)) {}
        if (input.kind != CANVAS_KEY) { continue; }
        if (input.key == 'q' || input.key == CANVAS_CLOSE) { break; }
        if (input.key == UOS_KEY_UP && row) { --row; }
        if (input.key == UOS_KEY_LEFT && column) { --column; }
        if (input.key == UOS_KEY_HOME) { row = column = 0; }
        if (input.key == UOS_KEY_RIGHT && column < PACK_BYTES - 1) { ++column; }
        if (input.key == UOS_KEY_DOWN &&
            (line_at(previous, old_size, row + 1) < old_size || line_at(content, new_size, row + 1) < new_size)) {
            ++row;
        }
    }
    gui_close(&window);
    return ok ? 0 : error("cannot present diff window");
}

static int diff(const char *path, bool index, bool graphical)
{
    const struct tree *old = index ? tip() : &staged;
    unsigned a = file_blob(old, path), b = file_blob(&staged, path);
    size_t old_size = 0, new_size = 0;
    if (a) {
        if (!decode(&blobs[a - 1], previous)) { return error("invalid original object"); }
        old_size = blobs[a - 1].size;
    }
    char working[DEV_PATH];
    (void)strlcpy(working, path, sizeof(working));
    if (index && b) {
        if (!decode(&blobs[b - 1], content)) { return error("invalid staged object"); }
        new_size = blobs[b - 1].size;
    } else if (!index) {
        int64_t status = path_status(working);
        if (status != UOS_ENOENT && (status || !dev_read(path, content, sizeof(content), &new_size))) {
            return error("cannot read working file");
        }
    }
    if (graphical) { return gui_diff(old_size, new_size); }
    if (old_size == new_size && !memcmp(previous, content, old_size)) { return 0; }
    char before[DEV_PATH], after[DEV_PATH];
    if (snprintf(before, sizeof(before), "a/%s", path) >= (int)sizeof(before) ||
        snprintf(after, sizeof(after), "b/%s", path) >= (int)sizeof(after)) {
        return error("path too long for diff");
    }
    int result = unified_diff_buffers(before, previous, old_size, after, content, new_size);
    if (result == 2) { printf("Binary or oversized diff: %s (%zu -> %zu bytes)\n", path, old_size, new_size); }
    return 0;
}

static int restore(const struct tree *tree, const char *path, bool write)
{
    unsigned blob = file_blob(tree, path);
    if (!blob) { return error("file does not exist in that revision"); }
    char working[DEV_PATH];
    (void)strlcpy(working, path, sizeof(working));
    int64_t status = path_status(working);
    if (status != 0 && status != UOS_ENOENT) { return error("invalid checkout destination"); }
    const struct blob *data = &blobs[blob - 1];
    if (!status) {
        size_t size;
        unsigned char hash[HASH];
        if (!dev_read(path, content, sizeof(content), &size)) { return error("cannot inspect checkout destination"); }
        digest(content, size, hash);
        if (!memcmp(data->hash, hash, HASH)) { return 0; }
        bool clean = false;
        for (unsigned i = 0; i < commit_count && !clean; ++i) {
            unsigned original = file_blob(&commits[i].tree, path);
            clean = original && !memcmp(blobs[original - 1].hash, hash, HASH);
        }
        if (!clean || (!file_blob(tip(), path) && !file_blob(&staged, path))) {
            return error("checkout would overwrite local changes or an untracked file");
        }
    }
    if (!write) { return 0; }
    if (!decode(data, content) || uos_replace(path, content, data->size) != (int64_t)data->size) {
        return error("checkout failed");
    }
    printf("restored %s\n", path);
    return 0;
}

static int checkout(const struct tree *tree, const char *single)
{
    if (single) { return restore(tree, single, true); }
    for (unsigned pass = 0; pass < 2; ++pass) {
        for (unsigned i = 0; i < tree->count; ++i) {
            if (restore(tree, tree->item[i].path, pass != 0)) { return 1; }
        }
    }
    return 0;
}

static int command(int64_t argc, const char *op, char *arg, char *extra)
{
    if (!strcmp(op, "init") && argc == 2) {
        if (path_status(repository) != UOS_ENOENT) { return error("repository already exists or is inaccessible"); }
        memcpy(pack, magic, sizeof(magic));
        used = sizeof(magic);
        if (!save()) { return error("cannot create repository"); }
        uos_puts("Repository initialized\n");
        return 0;
    }
    if (!load_pack()) { return error("repository missing, unreadable or damaged"); }
    if (!strcmp(op, "add") && (argc == 3 || (argc == 4 && !strcmp(arg, "-d")))) {
        return add(argc == 3 ? arg : extra, argc == 4);
    }
    if (!strcmp(op, "commit") && argc == 4 && !strcmp(arg, "-m") && strlen(extra) < MSG_BYTES && !strchr(extra, '\r') &&
        !strchr(extra, '\n')) {
        return commit(extra);
    }
    if (!strcmp(op, "log") && argc == 2) {
        for (unsigned i = commit_count; i > 0; --i) {
            char id[2 * HASH + 1];
            hex_id(commits[i - 1].id, id);
            printf("commit %s %s\n", id, commits[i - 1].message);
        }
        return 0;
    }
    if (!strcmp(op, "gui-diff") && argc == 3) {
        return path_valid(arg) ? diff(arg, false, true) : error("invalid diff path");
    }
    if (!strcmp(op, "diff") && (argc == 2 || argc == 3)) {
        if (argc == 3) { return path_valid(arg) ? diff(arg, false, false) : error("invalid diff path"); }
        const struct tree *head = tip();
        for (unsigned i = 0; i < staged.count; ++i) {
            if (diff(staged.item[i].path, true, false)) { return 1; }
        }
        for (unsigned i = 0; head && i < head->count; ++i) {
            const char *path = head->item[i].path;
            if (!file_blob(&staged, path) && diff(path, true, false)) { return 1; }
        }
        return 0;
    }
    if (!strcmp(op, "checkout") && (argc == 3 || (argc == 4 && path_valid(extra)))) {
        const struct tree *tree = revision(arg);
        return tree ? checkout(tree, argc == 4 ? extra : NULL) : error("unknown or ambiguous revision");
    }
    uos_puts(
        "Usage: ugit init | add [-d] FILE | commit -m MESSAGE | log | diff [FILE] | gui-diff FILE | checkout REV [FILE]\n");
    return 2;
}

int app_main(void)
{
    char cwd[DEV_PATH], op[16], arg[DEV_PATH] = {0}, extra[DEV_PATH] = {0};
    int64_t argc = uos_argc();
    if (argc < 2 || argc > 4 || uos_arg(1, op, sizeof(op)) <= 0 || (argc >= 3 && uos_arg(2, arg, sizeof(arg)) <= 0) ||
        (argc == 4 && uos_arg(3, extra, sizeof(extra)) <= 0)) {
        return error("expected a command and its arguments");
    }
    struct uos_fs_info fs;
    if (uos_getcwd(cwd, sizeof(cwd)) < 0 || (strcmp(cwd, "/data") && !dev_data_path(cwd)) || uos_statfs(".", &fs) ||
        (fs.flags & UOS_FS_READONLY) || fs.max_write_bytes < sizeof(magic)) {
        return error("start in a writable /data directory");
    }
    capacity = fs.max_write_bytes < PACK_BYTES ? (size_t)fs.max_write_bytes : PACK_BYTES;
    if (!strcmp(op, "log") || !strcmp(op, "diff") || !strcmp(op, "gui-diff")) { return command(argc, op, arg, extra); }
    if (strcmp(op, "init") && path_status(repository)) { return error("repository missing or inaccessible"); }
    int64_t status = path_status(lock_path);
    if (status != 0 && status != UOS_ENOENT) { return error("invalid repository lock"); }
    int64_t lock = uos_open(lock_path, UOS_WRITE | UOS_CREATE);
    if (lock < 0) { return error("repository is busy or lock cannot be opened"); }
    int result = command(argc, op, arg, extra);
    if (uos_close((uint64_t)lock) && !result) { result = error("lock close failed"); }
    return result;
}
