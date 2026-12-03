#ifndef OUROS_SYS_IOCTL_H
#define OUROS_SYS_IOCTL_H
#include "user_abi.h"
/* Requests and fixed-size result structures are defined in user_abi.h. */
int ioctl(int fd,unsigned long request,...);
#endif
