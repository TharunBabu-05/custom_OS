#ifndef OUROS_REGEX_H
#define OUROS_REGEX_H
#include <stddef.h>
/* POSIX basic and extended regular expressions (task 631).
 *
 * The overall match is leftmost-longest. Among matches of the same length,
 * submatches come from the first one in pattern order: alternatives left to
 * right, repetitions greedy. A repeated group reports its last iteration.
 * Extensions: \1-\9 also in ERE; \|, \+ and \? in BRE; \n and \t. */
typedef long regoff_t;
typedef struct {
    size_t re_nsub;
    void *program;
} regex_t;
typedef struct {
    regoff_t rm_so, rm_eo;
} regmatch_t;
enum { REG_EXTENDED = 1, REG_ICASE = 2, REG_NOSUB = 4, REG_NEWLINE = 8, REG_NOTBOL = 1, REG_NOTEOL = 2 };
enum {
    REG_NOMATCH = 1,
    REG_BADPAT,
    REG_ESPACE,
    REG_ECOLLATE,
    REG_ECTYPE,
    REG_EESCAPE,
    REG_ESUBREG,
    REG_EBRACK,
    REG_EPAREN,
    REG_EBRACE,
    REG_BADBR,
    REG_ERANGE,
    REG_BADRPT
};
enum { RE_DUP_MAX = 255 };
int regcomp(regex_t *, const char *, int);
int regexec(const regex_t *, const char *, size_t, regmatch_t[], int);
size_t regerror(int, const regex_t *, char *, size_t);
void regfree(regex_t *);
#endif
