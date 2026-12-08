#ifndef OUROS_SDK_STRING_H
#define OUROS_SDK_STRING_H

long strlen(char *text);
int strcmp(char *left, char *right);
int memcmp(void *left, void *right, long size);
void *memset(void *data, int byte, long size);
void *memcpy(void *destination, void *source, long size);

#endif
