#ifndef OUROS_SDK_LIBC_H
#define OUROS_SDK_LIBC_H
#include "user.h"

long strlen(char *text);
int strcmp(char *left, char *right);
void *memset(void *data, int byte, long size);
void *memcpy(void *destination, void *source, long size);

#endif
