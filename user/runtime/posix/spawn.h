#ifndef OUROS_SPAWN_H
#define OUROS_SPAWN_H
#include <sys/types.h>

typedef struct uos_spawn_file_actions posix_spawn_file_actions_t;
typedef struct uos_spawn_attributes posix_spawnattr_t;
int posix_spawn(pid_t *,const char *,const posix_spawn_file_actions_t *,
                const posix_spawnattr_t *,char *const [],char *const []);
#endif
