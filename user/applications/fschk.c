#include "user.h"
#include "libc.h"

static bool read_prefix(const char *path,const char *prefix)
{
    int64_t fd=uos_open(path,UOS_READ);
    if (fd<0) { return false; }
    char buffer[160];int64_t n=uos_read((uint64_t)fd,buffer,sizeof(buffer)-1);
    bool ok=n>0 && (size_t)n>=strlen(prefix) && !memcmp(buffer,prefix,strlen(prefix));
    return !uos_close((uint64_t)fd) && ok;
}
static int namespace_check(bool virtio)
{
    char path[64];
    if (!read_prefix("/proc/meminfo","MemTotal:") || !read_prefix("/proc/cpuinfo","processor") ||
        !read_prefix("/proc/mounts","ramfs /") || !read_prefix("/proc/net/tcp"," sl ") ||
        !read_prefix("/proc/uptime","")) { return 1; }
    if (snprintf(path,sizeof(path),"/proc/%llu/status",(unsigned long long)uos_getpid())<0 ||
        !read_prefix(path,"Name:")) { return 2; }
    if (snprintf(path,sizeof(path),"/proc/%llu/maps",(unsigned long long)uos_getpid())<0 ||
        !read_prefix(path,"00")) { return 3; }
    char data[32];
    int64_t fd=uos_nfd_open("/dev/null",UOS_READ|UOS_WRITE);
    if (fd<0 || uos_nfd_read((unsigned)fd,data,sizeof(data)) || uos_nfd_write((unsigned)fd,"sink",4)!=4 ||
        uos_ioctl((unsigned)fd,UOS_IOCTL_TTY_SIZE,data,sizeof(struct uos_tty_size))!=UOS_ENOTTY ||
        uos_nfd_close((unsigned)fd)) { return 4; }
    fd=uos_nfd_open("/dev/zero",UOS_READ);
    if (fd<0 || uos_nfd_read((unsigned)fd,data,sizeof(data))!=sizeof(data)) { return 5; }
    for (unsigned i=0;i<sizeof(data);++i) { if (data[i]) { return 5; } }
    if (uos_nfd_close((unsigned)fd)) { return 5; }
    fd=uos_nfd_open("/dev/random",UOS_READ);
    if (fd<0 || uos_nfd_read((unsigned)fd,data,sizeof(data))!=sizeof(data) || uos_nfd_close((unsigned)fd)) { return 6; }
    fd=uos_nfd_open("/dev/tty",UOS_READ|UOS_WRITE);
    struct uos_tty_size size;
    if (fd<0 || uos_ioctl((unsigned)fd,UOS_IOCTL_TTY_SIZE,&size,sizeof(size)) || !size.columns || !size.rows ||
        uos_nfd_close((unsigned)fd)) { return 7; }
    fd=uos_nfd_open("/dev/console",UOS_WRITE);
    if (fd<0 || uos_nfd_write((unsigned)fd,"device console ok\n",18)!=18 || uos_nfd_close((unsigned)fd)) { return 8; }
    fd=uos_nfd_open("/dev/vda",UOS_READ);
    if (virtio) {
        uint64_t capacity;
        unsigned char magic[2];
        if (fd<0 || uos_ioctl((unsigned)fd,UOS_IOCTL_BLOCK_BYTES,&capacity,sizeof(capacity)) || capacity<512 ||
            uos_nfd_seek((unsigned)fd,510,0)!=510 || uos_nfd_read((unsigned)fd,magic,2)!=2 ||
            magic[0]!=0x55 || magic[1]!=0xaa || uos_nfd_close((unsigned)fd)) { return 9; }
    } else if (fd>=0) { return 9; }
    uos_puts("PASS: live proc files, process maps, device I/O and checked ioctl.\n");return 0;
}
static int links(const char *directory,bool reopen)
{
    char file[64],alias[64],symbol[64],loop[64];
    if (snprintf(file,sizeof(file),"%s/item",directory)<0 || snprintf(alias,sizeof(alias),"%s/hard",directory)<0 ||
        snprintf(symbol,sizeof(symbol),"%s/sym",directory)<0 || snprintf(loop,sizeof(loop),"%s/loop",directory)<0) { return 10; }
    struct uos_file_metadata first,second;
    if (reopen) {
        if (!read_prefix(symbol,"after") || uos_vfs_control(UOS_VFS_STAT,alias,(uintptr_t)&first,0) ||
            first.links!=1 || !first.inode || (first.mode&0777)!=0600 ||
            !first.created || first.modified<first.created) { return 11; }
        uos_puts("PASS: v6 hard link, symbolic link, and inode mode survived remount.\n");return 0;
    }
    if (uos_mkdir(directory) || uos_call2(UOS_SYS_VFS_CONTROL,UOS_VFS_UMASK,077)<0 ||
        uos_replace(file,"before",6)!=6 || uos_vfs_control(UOS_VFS_LINK,file,(uintptr_t)alias,strlen(alias)) ||
        uos_vfs_control(UOS_VFS_SYMLINK,"hard",(uintptr_t)symbol,strlen(symbol)) ||
        uos_vfs_control(UOS_VFS_SYMLINK,"loop",(uintptr_t)loop,strlen(loop))) { return 12; }
    if (uos_vfs_control(UOS_VFS_STAT,file,(uintptr_t)&first,0) ||
        uos_vfs_control(UOS_VFS_STAT,symbol,(uintptr_t)&second,0) || first.inode!=second.inode || !first.inode ||
        first.links!=2 || second.links!=2 || (first.mode&0777)!=0600 ||
        !first.created || first.modified<first.created) { return 13; }
    if (uos_vfs_control(UOS_VFS_LSTAT,symbol,(uintptr_t)&second,0) || (second.mode&0170000)!=0120000 ||
        uos_nfd_open(loop,UOS_READ)!=UOS_ELOOP || uos_remove(loop,0)) { return 14; }
    char target[10];
    if (uos_vfs_control(UOS_VFS_READLINK,symbol,(uintptr_t)target,sizeof(target))!=4 || memcmp(target,"hard",4)) { return 15; }
    int64_t fd=uos_open(alias,UOS_READ);
    if (fd<0 || uos_replace(file,"busy",4)>=0 || uos_close((uint64_t)fd)) { return 16; }
    if (uos_vfs_control(UOS_VFS_CHMOD,alias,0400,0) || uos_nfd_open(file,UOS_WRITE)>=0 ||
        uos_vfs_control(UOS_VFS_CHMOD,file,0600,0) || uos_replace(file,"after",5)!=5 ||
        !read_prefix(alias,"after") || uos_remove(file,0) || !read_prefix(symbol,"after")) { return 17; }
    uos_puts("PASS: link traversal, ELOOP, hard-link identity, permissions, leases and unlink.\n");return 0;
}
static int fat(void)
{
    const char *path="/boot/OurOS FAT32 sample.txt";
    int64_t fd=uos_open(path,UOS_READ|UOS_WRITE|UOS_CREATE|UOS_EXCL);
    if (fd<0) { return 20; }
    if (uos_write_file((uint64_t)fd,"FAT write",9)!=9 || uos_ftruncate((uint64_t)fd,1030)) { return 21; }
    char buffer[8];
    if (uos_pread((uint64_t)fd,buffer,sizeof(buffer),1022)!=sizeof(buffer)) { return 22; }
    for (unsigned i=0;i<sizeof(buffer);++i) { if (buffer[i]) { return 22; } }
    if (uos_ftruncate((uint64_t)fd,9) || uos_close((uint64_t)fd) || !read_prefix(path,"FAT write")) { return 23; }
    uos_puts("PASS: writable FAT32 LFN and descriptor truncation.\n");return 0;
}
static int framebuffer(void)
{
    int64_t fd=uos_nfd_open("/dev/fb0",UOS_READ|UOS_WRITE);
    if (fd<0) { return 30; }
    struct uos_fb_mode mode;
    unsigned char old[4],readback[4],sample[]={1,2,3,4};
    if (uos_ioctl((unsigned)fd,UOS_IOCTL_FB_MODE,&mode,sizeof(mode)) || mode.width!=320 ||
        mode.height!=192 || mode.stride!=1288 || mode.bytes<(uint64_t)mode.stride*mode.height ||
        uos_nfd_read((unsigned)fd,old,sizeof(old))!=sizeof(old) || uos_nfd_seek((unsigned)fd,0,0) ||
        uos_nfd_write((unsigned)fd,sample,sizeof(sample))!=sizeof(sample) || uos_nfd_seek((unsigned)fd,0,0) ||
        uos_nfd_read((unsigned)fd,readback,sizeof(readback))!=sizeof(readback) || memcmp(sample,readback,sizeof(sample)) ||
        uos_nfd_seek((unsigned)fd,0,0) || uos_nfd_write((unsigned)fd,old,sizeof(old))!=sizeof(old) ||
        uos_nfd_close((unsigned)fd)) { return 31; }
    uos_puts("PASS: framebuffer device geometry, positioned pixel I/O and restore.\n");return 0;
}
int app_main(void)
{
    char mode[24];
    if (uos_argc()!=2 || uos_arg(1,mode,sizeof(mode))<=0) { return 2; }
    if (!strcmp(mode,"fat")) { return fat(); }
    if (!strcmp(mode,"ram")) { return links("/tmp/linkcheck",false); }
    if (!strcmp(mode,"data")) { return links("/data/linkcheck",false); }
    if (!strcmp(mode,"data-reopen")) { return links("/data/linkcheck",true); }
    if (!strcmp(mode,"fb")) { return framebuffer(); }
    return namespace_check(!strcmp(mode,"virtio"));
}
