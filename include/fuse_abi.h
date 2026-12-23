#ifndef OUROS_FUSE_ABI_H
#define OUROS_FUSE_ABI_H
#include "user_abi.h"

enum { UOS_IOCTL_FUSE_MOUNT = 48, UOS_IOCTL_FUSE_NEXT, UOS_IOCTL_FUSE_REPLY, UOS_IOCTL_FUSE_UNMOUNT };
enum { UOS_FUSE_LOOKUP = 1, UOS_FUSE_READDIR, UOS_FUSE_READ, UOS_FUSE_WRITE };
enum { UOS_FUSE_OK, UOS_FUSE_MISSING, UOS_FUSE_DENIED, UOS_FUSE_IO };
enum { UOS_FUSE_DATA = 512, UOS_FUSE_PATH = 256 };
struct uos_fuse_message {
    uint64_t id, offset, size;
    uint32_t operation, bytes, status, type, readonly, reserved;
    char path[UOS_FUSE_PATH];
    unsigned char data[UOS_FUSE_DATA];
};
#endif
