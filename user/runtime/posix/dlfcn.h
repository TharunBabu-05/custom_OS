#ifndef OUROS_DLFCN_H
#define OUROS_DLFCN_H

#define RTLD_LAZY   1
#define RTLD_NOW    2
#define RTLD_LOCAL  0
#define RTLD_GLOBAL 4

void *dlopen(const char *path,int flags);
void *dlsym(void *handle,const char *symbol);
int dlclose(void *handle);
char *dlerror(void);

#endif
