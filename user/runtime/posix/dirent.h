#ifndef OUROS_DIRENT_H
#define OUROS_DIRENT_H
#include <stdint.h>

#define DT_UNKNOWN 0
#define DT_DIR 4
#define DT_REG 8
#define DT_LNK 10

struct dirent {
    uint64_t d_ino;
    unsigned char d_type;
    char d_name[256];
};

typedef struct uos_dir DIR;

DIR *opendir(const char *path);
struct dirent *readdir(DIR *dir);
void rewinddir(DIR *dir);
int closedir(DIR *dir);
#endif
