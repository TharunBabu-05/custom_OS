#ifndef OUROS_FUSE_H
#define OUROS_FUSE_H
#include "vfs.h"
#include "fuse_abi.h"

void fuse_begin(uint64_t owner, uint64_t pc);
bool fuse_end(void);
void fuse_cancel(uint64_t owner);
enum fs_result fuse_ioctl(uint64_t owner, unsigned cmd, void *, size_t);
unsigned fuse_ready(uint64_t owner);
bool fuse_path(const char *);
bool fuse_io_busy(const char *);
enum fs_result fuse_readdir(const char *, uint64_t, struct uos_entry *, bool *);
#endif
