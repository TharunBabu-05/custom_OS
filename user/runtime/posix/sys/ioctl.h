#ifndef OUROS_SYS_IOCTL_H
#define OUROS_SYS_IOCTL_H
#include "user_abi.h"
#define TIOCGWINSZ 0x5413
struct winsize {
    unsigned short ws_row, ws_col, ws_xpixel, ws_ypixel;
};
/* Requests and fixed-size result structures are defined in user_abi.h. */
int ioctl(int fd, unsigned long request, ...);
#endif
