#ifndef OUROS_REGEX_H
#define OUROS_REGEX_H
#include <stddef.h>
typedef long regoff_t;
typedef struct {
    size_t re_nsub;
    void *program;
} regex_t;
typedef struct {
    regoff_t rm_so, rm_eo;
} regmatch_t;
enum { REG_EXTENDED = 1, REG_ICASE = 2, REG_NOSUB = 4, REG_NEWLINE = 8, REG_NOTBOL = 1, REG_NOTEOL = 2 };
enum { REG_NOMATCH = 1, REG_BADPAT, REG_ESPACE };
int regcomp(regex_t *, const char *, int);
int regexec(const regex_t *, const char *, size_t, regmatch_t[], int);
size_t regerror(int, const regex_t *, char *, size_t);
void regfree(regex_t *);
#endif
