#ifndef OUROS_SYS_MMAN_H
#define OUROS_SYS_MMAN_H
#include <sys/types.h>
#define PROT_NONE 0
#define PROT_READ 1
#define PROT_WRITE 2
#define PROT_EXEC 4
#define MAP_SHARED 1
#define MAP_PRIVATE 2
#define MAP_ANONYMOUS 32
#define MAP_ANON MAP_ANONYMOUS
#define MAP_FAILED ((void *)-1)
#define MS_SYNC 4
void *mmap(void *, size_t, int, int, int, off_t);
int munmap(void *, size_t);
int mprotect(void *, size_t, int);
int msync(void *, size_t, int);
/* Shared memory objects (task 578). Names are "/" and up to 30 printable
 * characters without "/". mode is accepted and ignored: objects belong to
 * their creator's user. MAP_SHARED | MAP_ANONYMOUS memory is a memfd. */
#define MFD_CLOEXEC 1U
int shm_open(const char *name, int flags, mode_t mode);
int shm_unlink(const char *name);
int memfd_create(const char *name, unsigned flags);
#endif
