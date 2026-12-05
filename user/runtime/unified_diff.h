#ifndef OS_UNIFIED_DIFF_H
#define OS_UNIFIED_DIFF_H
#include <stddef.h>
int unified_diff_buffers(const char *old,const void *before,size_t before_bytes,
                         const char *new,const void *after,size_t after_bytes);
int unified_diff_main(void);
int unified_patch_main(void);
#endif
