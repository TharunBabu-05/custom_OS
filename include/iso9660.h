#ifndef OUROS_ISO9660_H
#define OUROS_ISO9660_H
#include "vfs.h"

struct iso_node {
    uint32_t block,bytes;
    bool directory,hidden;
    char name[RAMFS_NAME_MAX+1],link[RAMFS_PATH_MAX];
};
struct iso_volume {
    enum fs_result (*read)(void *,uint64_t,void *,size_t);
    void *context;
    uint64_t bytes;
    struct iso_node root;
    unsigned susp_skip;
    bool susp;
};
enum fs_result iso_mount(struct iso_volume *,uint64_t,
                         enum fs_result (*)(void *,uint64_t,void *,size_t),void *);
enum fs_result iso_lookup(const struct iso_volume *,const char *,struct iso_node *);
enum fs_result iso_list(const struct iso_volume *,const char *,ramfs_emit,void *);
enum fs_result iso_read(const struct iso_volume *,const struct iso_node *,uint64_t,void *,size_t,size_t *);
bool iso_command(const char *,uintptr_t);
#endif
