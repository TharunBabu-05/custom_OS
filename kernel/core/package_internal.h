#ifndef OUROS_PACKAGE_INTERNAL_H
#define OUROS_PACKAGE_INTERNAL_H
#include "package.h"
#include "app_args.h"
#include "vfs.h"
enum fs_result package_data_writable_volume(struct vfs_volume_info *out);
void package_set_private_mode(const char *path, unsigned mode);

bool package_trust_command(const struct app_args *args);
uint64_t package_trust_epoch(void);
enum fs_result package_rotation_stage(const char *source);
enum fs_result package_rotation_staged(bool commit);
#endif
