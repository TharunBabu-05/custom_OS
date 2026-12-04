#ifndef OUROS_OURHV_H
#define OUROS_OURHV_H
#include "ramfs.h"
#include <stdbool.h>
void ourhv_init(unsigned long boot_el);
bool ourhv_available(void);
bool ourhv_command(const char *line);
enum fs_result ourhv_ioctl(uint64_t owner,unsigned request,void *data,size_t bytes);
void ourhv_close_owner(uint64_t owner);
#endif
