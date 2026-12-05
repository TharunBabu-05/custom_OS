#ifndef OUROS_SDK_USER_H
#define OUROS_SDK_USER_H

#define UOS_READ 1
#define UOS_WRITE 2
#define UOS_CREATE 4
#define UOS_TRUNC 8
#define NULL 0

long uos_write(void *text, long bytes);
long uos_puts(char *text);
long uos_read(long handle, void *buffer, long bytes);
long uos_write_file(long handle, void *buffer, long bytes);
long uos_open(char *path, int flags);
long uos_close(long handle);
long uos_getpid(void);
long uos_time_ms(void);
long uos_sleep_ms(long milliseconds);
void uos_exit(int code);

#endif
