#ifndef OUROS_NINEP_H
#define OUROS_NINEP_H
#include "ramfs.h"
#include <stdint.h>

enum { NINEP_MESSAGE = 8192 };
struct ninep {
    void *context;
    bool (*exchange)(void *, const void *, size_t, void *, size_t, size_t *);
    uint8_t request[NINEP_MESSAGE], reply[NINEP_MESSAGE];
    unsigned msize, tag;
    bool failed;
};
struct ninep_info {
    uint64_t bytes;
    bool directory;
};
enum fs_result ninep_attach(struct ninep *, const char *export);
enum fs_result ninep_stat(struct ninep *, const char *path, struct ninep_info *);
enum fs_result ninep_read(struct ninep *, const char *path, uint64_t offset, void *, size_t, size_t *);
enum fs_result ninep_list(struct ninep *, const char *path, ramfs_emit, void *);
#endif
