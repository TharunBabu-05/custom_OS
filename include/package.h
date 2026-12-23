#ifndef OS_PACKAGE_H
#define OS_PACKAGE_H
#include "ramfs.h"

enum {
    PACKAGE_TRUST_LIST=0,
    PACKAGE_TRUST_CLEAR=1,
    PACKAGE_TRUST_SET=2,
    PACKAGE_TRUST_ADD=3,
    PACKAGE_TRUST_DROP=4,
    PACKAGE_TRUST_SAVE=5
};

struct block_device;
void package_rescue_install(const char *arguments,const struct block_device *device);
bool package_command(const char *verb,const char *arguments);
enum fs_result package_path(const char *name,char out[RAMFS_PATH_MAX]);
struct proc_output;
void package_desktop_entries(struct proc_output *);
enum { PACKAGE_LINK_PINS=5 };
enum fs_result package_library(const char *program,const char *name,char path[RAMFS_PATH_MAX],unsigned *pin);
bool package_link_retain(unsigned pin);
void package_link_release(unsigned pin);
bool package_signature_trusted(const unsigned char key[64],const void *body,size_t bytes,
                               const unsigned char signature[64]);
/* Pins from the data volume's store, or this boot's session pins when no
 * store exists. Built-in kernel pins are not listed here. */
enum fs_result package_trust_info(unsigned char pins_out[4][32],unsigned *count_out,uint64_t *epoch_out);
/* Number of package signing pins compiled into this kernel. */
unsigned package_trust_builtin_count(void);
enum fs_result package_trust_update(unsigned op,const unsigned char pin[32]);
enum fs_result package_rotate_bytes(const unsigned char *raw,size_t bytes);
enum fs_result package_rotate_file(const char *path);
enum fs_result package_refresh_file(const char *catalog_path,const char *index_path);
enum fs_result package_install_release(const char *catalog_path,const char *index_path,
                                       const char *name,const char *version);
struct uos_pkg_report;
enum fs_result package_ui(unsigned op,unsigned index,const char *name,const char *version,
                          const unsigned char expected[32],struct uos_pkg_report *);
enum fs_result package_remove_release(const char *name);
#endif
