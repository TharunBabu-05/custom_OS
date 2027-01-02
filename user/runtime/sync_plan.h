#ifndef OUROS_SYNC_PLAN_H
#define OUROS_SYNC_PLAN_H
/* One-way directory synchronisation (task 709): which files to copy,
 * update or delete so that a target tree matches a source tree, decided
 * by size and then SHA-256 (lib/sha256.c). The file system is reached
 * only through callbacks, so host tests can use in-memory trees. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { SP_NAME_BYTES = 32, SP_PATH_BYTES = 256, SP_ENTRIES = 2048, SP_CHUNK = 512, SP_LISTED = 65536 };

enum sp_side { SP_SOURCE, SP_TARGET };
enum sp_kind { SP_MISSING, SP_FILE, SP_DIRECTORY };
/* MKDIR, COPY (a new file) and UPDATE (a changed file) create; DELETE
 * (a file) and RMDIR (an empty directory) remove; CONFLICT is a file
 * where the other side has a directory, or the reverse, without delete. */
enum sp_action { SP_MKDIR, SP_COPY, SP_UPDATE, SP_DELETE, SP_RMDIR, SP_CONFLICT };

struct sp_entry {
    uint64_t bytes;
    unsigned kind;
    char name[SP_NAME_BYTES];
};

/* Paths are relative to a side's root, which is "". */
struct sp_source {
    /* Kind and size of path: 0, with kind SP_MISSING if it does not
     * exist, or -1 on an error. */
    int (*stat)(void *context, enum sp_side, const char *path, struct sp_entry *entry);
    /* The index-th entry (from 0) of the directory at path, in any order:
     * 1 with *entry filled, 0 past the last one, -1 on an error. */
    int (*list)(void *context, enum sp_side, const char *path, unsigned index, struct sp_entry *entry);
    /* Up to capacity bytes of the file at path from offset: the count
     * read, 0 at its end, or -1 on an error. */
    int64_t (*read)(void *context, enum sp_side, const char *path, uint64_t offset, void *buffer, size_t capacity);
    /* Carries out one action on the target, or only reports it in a dry
     * run. entry is the source entry, or the target entry for DELETE,
     * RMDIR and CONFLICT. false stops the synchronisation. */
    bool (*act)(void *context, enum sp_action, const char *path, const struct sp_entry *entry);
    void *context;
};

struct sp_options {
    bool delete_extra; /* --delete: remove what the source does not have */
};

struct sp_totals {
    unsigned long made, copied, updated, deleted, unchanged, conflicts;
    uint64_t bytes; /* copied and updated */
};

enum sp_result { SP_OK, SP_NOT_DIRECTORY, SP_READ, SP_LIMIT, SP_STOPPED };

struct sp_sync {
    struct sp_options options;
    struct sp_source source;
    struct sp_totals totals;
    unsigned used;
    size_t length;
    char path[SP_PATH_BYTES];
    unsigned char chunk[SP_CHUNK];
    struct sp_entry pool[SP_ENTRIES];
};

void sp_init(struct sp_sync *, const struct sp_options *, const struct sp_source *);
/* Walks both trees in name order and reports each action through act.
 * The target need not exist: its root is made first. The plan never
 * depends on an action having been carried out, so a dry run reports
 * what a real run does. SP_NOT_DIRECTORY: the source root is not a
 * directory. SP_LIMIT: more than SP_ENTRIES names listed at once along
 * one path, or a path longer than SP_PATH_BYTES. */
enum sp_result sp_run(struct sp_sync *);
/* SHA-256 of the file at path, which must be exactly bytes long. */
bool sp_digest(struct sp_sync *, enum sp_side, const char *path, uint64_t bytes, unsigned char digest[32]);

/* Joins path to the directory cwd (both may be relative) and removes
 * ".", ".." and repeated slashes. false if the result is too long. */
bool sp_normalize(const char *cwd, const char *path, char out[SP_PATH_BYTES]);
/* Whether normalized paths a and b are equal or one lies inside the
 * other, which a synchronisation must refuse. */
bool sp_nested(const char *a, const char *b);
#endif
