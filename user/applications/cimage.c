/* cimage: build container images from a recipe (task 611).
 *
 *   cimage build RECIPE NAME   build /data/images/NAME.img and NAME.root
 *   cimage id NAME             print the image ID
 *   cimage layers NAME         print its layer IDs, bottom first
 *
 * A recipe has one instruction per line ('#' starts a comment):
 *   FROM IMAGE            start from another image's layers and settings
 *   COPY SOURCE DEST      add a file (SOURCE outside, DEST inside the image)
 *   WRITE DEST TEXT...    add a file holding TEXT and a newline
 *   ENTRY PROGRAM ARGS... what `contain run` starts
 *   LIMIT PAGES CPU_US    memory pages and CPU microseconds per 100 ms
 *   PLEDGE PROMISES       promise groups for the entry (pledge.h)
 *   UNVEIL PATH RIGHTS    a path the entry may use (rights r w c x)
 * Every COPY and WRITE is a layer stored once under /data/images/layers by
 * content: its ID is the first 96 bits of the SHA-256 of its file list with
 * each file's SHA-256,
 * so images share layers and the same recipe always gives the same layer
 * and image IDs. NAME.root merges the layers on OurFS v7: a snapshot of the
 * first layer with later layers' files reflinked over it. */
#include "libc.h"
#include "sha256.h"
#include "user.h"

enum { LINES = 32, LINE = 192, LAYERS = 16 };
static const char store[] = "/data/images", layer_store[] = "/data/images/layers";

struct image {
    char layers[LAYERS][33], files[LAYERS][128];
    unsigned count;
    char entry[LINE], pledge[64], unveil[4][96];
    unsigned unveils, pages, cpu;
};

static void hex(const unsigned char *bytes, unsigned n, char *out)
{
    static const char digits[] = "0123456789abcdef";
    for (unsigned i = 0; i < n; ++i) {
        out[2 * i] = digits[bytes[i] >> 4];
        out[2 * i + 1] = digits[bytes[i] & 15];
    }
    out[2 * n] = 0;
}

static int64_t read_text(const char *path, char *out, size_t capacity)
{
    int64_t h = uos_open(path, UOS_READ), used = 0;
    if (h < 0) { return h; }
    for (;;) {
        size_t want = capacity - 1 - (size_t)used;
        if (want > 512) { want = 512; }
        int64_t n = want ? uos_read((uint64_t)h, out + used, want) : 0;
        if (n <= 0) { break; }
        used += n;
    }
    (void)uos_close((uint64_t)h);
    out[used] = 0;
    return used;
}

/* Create every directory on the way to path's parent. */
static void parents(const char *path)
{
    char dir[256];
    size_t n = strlen(path);
    if (n >= sizeof(dir)) { return; }
    memcpy(dir, path, n + 1);
    for (size_t i = 1; i < n; ++i) {
        if (dir[i] != '/') { continue; }
        dir[i] = 0;
        (void)uos_mkdir(dir);
        dir[i] = '/';
    }
}

static bool exists(const char *path)
{
    struct uos_entry e;
    return !uos_stat(path, &e);
}

/* Stage one file as a layer and publish it under its content ID. */
static bool add_layer(struct image *im, const char *dest, const char *source, const char *text)
{
    char stage[256], file[256], listing[256], id_path[256];
    unsigned char digest[32];
    char file_hex[65], id_hex[65];
    if (im->count == LAYERS || dest[0] != '/' || strlen(dest) >= sizeof(im->files[0])) { return false; }
    snprintf(stage, sizeof(stage), "%s/.stage", layer_store);
    snprintf(file, sizeof(file), "%s%s", stage, dest);
    parents(file);
    (void)uos_remove(file, 0);
    int64_t r = source ? uos_copy(source, file) : uos_replace(file, text, strlen(text));
    if (r < 0 || uos_filehash(file, digest)) {
        printf("cimage: cannot add %s\n", dest);
        return false;
    }
    hex(digest, 32, file_hex);
    snprintf(listing, sizeof(listing), "OURLAYER1\n%s\t%s\n", dest, file_hex);
    struct sha256 sum;
    sha256_init(&sum);
    sha256_update(&sum, listing, strlen(listing));
    sha256_final(&sum, digest);
    hex(digest, 12, id_hex); /* 24 hex digits: file names stop at 31 */
    snprintf(id_path, sizeof(id_path), "%s/%s", layer_store, id_hex);
    if (exists(id_path)) {
        (void)uos_remove(file, 0); /* already stored: layers are shared */
    } else {
        char target[256];
        snprintf(target, sizeof(target), "%s%s", id_path, dest);
        parents(target);
        if (uos_rename(file, target)) {
            printf("cimage: cannot store layer %s\n", id_hex);
            return false;
        }
    }
    memcpy(im->layers[im->count], id_hex, 33);
    memcpy(im->files[im->count++], dest, strlen(dest) + 1);
    return true;
}

static void manifest_text(const struct image *im, char *out, size_t capacity)
{
    size_t n = (size_t)snprintf(out, capacity, "OURIMG1\n");
    for (unsigned i = 0; i < im->count; ++i) {
        n += (size_t)snprintf(out + n, capacity - n, "layer %s %s\n", im->layers[i], im->files[i]);
    }
    n += (size_t)snprintf(
        out + n, capacity - n, "entry %s\nlimit %u %u\npledge %s\n", im->entry, im->pages, im->cpu,
        im->pledge[0] ? im->pledge : "-");
    for (unsigned i = 0; i < im->unveils; ++i) {
        n += (size_t)snprintf(out + n, capacity - n, "unveil %s\n", im->unveil[i]);
    }
}

static bool load(const char *name, struct image *im, char id[65])
{
    static char text[4096];
    char path[160];
    snprintf(path, sizeof(path), "%s/%s.img", store, name);
    if (read_text(path, text, sizeof(text)) <= 0 || strncmp(text, "OURIMG1\n", 8)) { return false; }
    memset(im, 0, sizeof(*im));
    for (char *line = text, *next; *line; line = next) {
        next = strchr(line, '\n');
        if (!next) { return false; }
        *next++ = 0;
        if (!strncmp(line, "layer ", 6) && im->count < LAYERS && strlen(line) > 6 + 25 &&
            strlen(line) < 6 + 25 + sizeof(im->files[0])) {
            memcpy(im->layers[im->count], line + 6, 24);
            im->layers[im->count][24] = 0;
            snprintf(im->files[im->count++], sizeof(im->files[0]), "%s", line + 6 + 25);
        } else if (!strncmp(line, "entry ", 6)) {
            snprintf(im->entry, sizeof(im->entry), "%s", line + 6);
        } else if (!strncmp(line, "limit ", 6)) {
            sscanf(line + 6, "%u %u", &im->pages, &im->cpu);
        } else if (!strncmp(line, "pledge ", 7) && strcmp(line + 7, "-")) {
            snprintf(im->pledge, sizeof(im->pledge), "%s", line + 7);
        } else if (!strncmp(line, "unveil ", 7) && im->unveils < 4) {
            snprintf(im->unveil[im->unveils++], sizeof(im->unveil[0]), "%s", line + 7);
        } else if (!strncmp(line, "id ", 3)) {
            snprintf(id, 65, "%s", line + 3);
        }
    }
    return im->count && id[0];
}

/* Remove a merged root by its layers' files, deepest directories last. */
static void remove_root(const char *root, const struct image *im)
{
    char path[256];
    for (unsigned i = 0; i < im->count; ++i) {
        snprintf(path, sizeof(path), "%s%s", root, im->files[i]);
        (void)uos_remove(path, 0);
        for (char *slash = strrchr(path, '/'); slash && slash > path + strlen(root); slash = strrchr(path, '/')) {
            *slash = 0;
            (void)uos_remove(path, 1);
        }
    }
    (void)uos_remove(root, 1);
}

static int build(const char *recipe, const char *name)
{
    static char text[4096], manifest[4096];
    static struct image im, old, base;
    char root[160], path[160];
    im = (struct image){.pages = 256, .cpu = 100000};
    char old_id[65] = "";
    if (read_text(recipe, text, sizeof(text)) <= 0) {
        printf("cimage: cannot read %s\n", recipe);
        return 1;
    }
    (void)uos_mkdir(store);
    (void)uos_mkdir(layer_store);
    unsigned line_number = 0;
    for (char *line = text, *next; line && *line; line = next) {
        next = strchr(line, '\n');
        if (next) { *next++ = 0; }
        ++line_number;
        size_t n = strlen(line);
        if (n && line[n - 1] == '\r') { line[--n] = 0; }
        while (*line == ' ') { ++line; }
        if (!*line || *line == '#') { continue; }
        char word[16] = "", a[160] = "", b[160] = "";
        int fields = sscanf(line, "%15s %159s %159s", word, a, b);
        const char *rest = strchr(line, ' ');
        bool ok = true;
        if (!strcmp(word, "FROM") && fields == 2) {
            char id[65] = "";
            ok = !im.count && load(a, &base, id);
            if (ok) {
                memcpy(im.layers, base.layers, sizeof(im.layers));
                memcpy(im.files, base.files, sizeof(im.files));
                im.count = base.count;
                memcpy(im.entry, base.entry, sizeof(im.entry));
                memcpy(im.pledge, base.pledge, sizeof(im.pledge));
                memcpy(im.unveil, base.unveil, sizeof(im.unveil));
                im.unveils = base.unveils;
                im.pages = base.pages;
                im.cpu = base.cpu;
            }
        } else if (!strcmp(word, "COPY") && fields == 3) {
            ok = add_layer(&im, b, a, NULL);
        } else if (!strcmp(word, "WRITE") && fields >= 2) {
            const char *body = strchr(rest + 1, ' ');
            char content[LINE];
            snprintf(content, sizeof(content), "%s\n", body ? body + 1 : "");
            ok = add_layer(&im, a, NULL, content);
        } else if (!strcmp(word, "ENTRY") && fields >= 2) {
            snprintf(im.entry, sizeof(im.entry), "%s", rest + 1);
        } else if (!strcmp(word, "LIMIT") && fields == 3) {
            ok = sscanf(a, "%u", &im.pages) == 1 && sscanf(b, "%u", &im.cpu) == 1 && im.pages && im.cpu >= 1000;
        } else if (!strcmp(word, "PLEDGE") && fields == 2) {
            snprintf(im.pledge, sizeof(im.pledge), "%s", a);
        } else if (!strcmp(word, "UNVEIL") && fields == 3 && im.unveils < 4) {
            snprintf(im.unveil[im.unveils++], sizeof(im.unveil[0]), "%s %s", a, b);
        } else {
            ok = false;
        }
        if (!ok) {
            printf("cimage: %s line %u is invalid\n", recipe, line_number);
            return 2;
        }
    }
    if (!im.count || !im.entry[0]) {
        printf("cimage: an image needs a file and an ENTRY\n");
        return 2;
    }
    /* Replace an older build of NAME: its root goes, its layers stay. */
    snprintf(root, sizeof(root), "%s/%s.root", store, name);
    if (load(name, &old, old_id)) { remove_root(root, &old); }
    for (unsigned i = 0; i < im.count; ++i) {
        char layer[160], from[256], to[256];
        snprintf(layer, sizeof(layer), "%s/%s", layer_store, im.layers[i]);
        if (!i) {
            if (uos_snapshot(layer, root)) {
                printf("cimage: cannot snapshot layer %s\n", im.layers[i]);
                return 1;
            }
            continue;
        }
        snprintf(from, sizeof(from), "%s%s", layer, im.files[i]);
        snprintf(to, sizeof(to), "%s%s", root, im.files[i]);
        parents(to);
        (void)uos_remove(to, 0);
        if (uos_reflink(from, to)) {
            printf("cimage: cannot merge layer %s\n", im.layers[i]);
            return 1;
        }
    }
    char id[65];
    unsigned char digest[32];
    manifest_text(&im, manifest, sizeof(manifest));
    struct sha256 sum;
    sha256_init(&sum);
    sha256_update(&sum, manifest, strlen(manifest));
    sha256_final(&sum, digest);
    hex(digest, 32, id);
    size_t n = strlen(manifest);
    snprintf(manifest + n, sizeof(manifest) - n, "id %s\n", id);
    snprintf(path, sizeof(path), "%s/%s.img", store, name);
    if (uos_replace(path, manifest, strlen(manifest)) < 0) {
        printf("cimage: cannot write %s\n", path);
        return 1;
    }
    printf("image %s id=%s layers=%u\n", name, id, im.count);
    return 0;
}

int app_main(void)
{
    char verb[16], a[160], b[64];
    int64_t argc = uos_argc();
    if (argc < 3 || uos_arg(1, verb, sizeof(verb)) <= 0 || uos_arg(2, a, sizeof(a)) <= 0) {
        uos_puts("Usage: cimage build RECIPE NAME | id NAME | layers NAME\n");
        return 2;
    }
    if (!strcmp(verb, "build") && argc == 4 && uos_arg(3, b, sizeof(b)) > 0) { return build(a, b); }
    struct image im;
    char id[65] = "";
    if (argc != 3 || !load(a, &im, id)) {
        printf("cimage: no image %s\n", a);
        return 1;
    }
    if (!strcmp(verb, "id")) {
        printf("image %s id=%s\n", a, id);
        return 0;
    }
    if (!strcmp(verb, "layers")) {
        for (unsigned i = 0; i < im.count; ++i) { printf("layer %u %s %s\n", i, im.layers[i], im.files[i]); }
        return 0;
    }
    uos_puts("Usage: cimage build RECIPE NAME | id NAME | layers NAME\n");
    return 2;
}
