#ifndef OUR_OS_LIBC_H
#define OUR_OS_LIBC_H
/* A small original C library subset for OurOS EL0 programs.
 *
 * Link libuos.a with an ELF linker script that provides writable globals.
 * The formatter uses FP/SIMD and the kernel saves those registers per
 * process. memcpy and memset come from lib/memory.c. File streams buffer
 * data. The direct printf/puts functions still write immediately. */
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* string.h */
void *memcpy(void *destination, const void *source, size_t count);
void *memset(void *destination, int value, size_t count);
void *memmove(void *destination, const void *source, size_t count);
int memcmp(const void *a, const void *b, size_t count);
void *memchr(const void *s, int c, size_t count);
size_t strlen(const char *s);
size_t strnlen(const char *s, size_t limit);
int strcmp(const char *a, const char *b);
int strncmp(const char *a, const char *b, size_t count);
char *strcpy(char *destination, const char *source);
char *strncpy(char *destination, const char *source, size_t count);
/* POSIX.1-2024: copies at most capacity - 1 bytes, always terminates when
 * capacity > 0, and returns strlen(source). A result >= capacity means the
 * copy was truncated. */
size_t strlcpy(char *destination, const char *source, size_t capacity);
char *strcat(char *destination, const char *source);
char *strchr(const char *s, int c);
char *strrchr(const char *s, int c);
char *strstr(const char *haystack, const char *needle);
size_t strspn(const char *s, const char *accept);
size_t strcspn(const char *s, const char *reject);
char *strdup(const char *s);

/* ctype.h */
int isdigit(int c);
int isxdigit(int c);
int isalpha(int c);
int isalnum(int c);
int isspace(int c);
int isupper(int c);
int islower(int c);
int isprint(int c);
int ispunct(int c);
int toupper(int c);
int tolower(int c);

/* stdlib.h */
void *malloc(size_t bytes);
void *calloc(size_t count, size_t bytes);
void *realloc(void *pointer, size_t bytes);
void free(void *pointer);
long strtol(const char *s, char **end, int base);
unsigned long strtoul(const char *s, char **end, int base);
long long strtoll(const char *s, char **end, int base);
unsigned long long strtoull(const char *s, char **end, int base);
int atoi(const char *s);
long atol(const char *s);
int abs(int n);
long labs(long n);
void qsort(void *base, size_t count, size_t size, int (*compare)(const void *, const void *));
void *bsearch(const void *key, const void *base, size_t count, size_t size, int (*compare)(const void *, const void *));
/* Copies the value into a library-owned buffer that the next call reuses. */
char *getenv(const char *name);
void exit(int code) __attribute__((noreturn));

/* stdio.h: d i u x X o p s c %, f F e E; flags - + space 0 #; width and
 * precision (also *); length hh h l ll z t j. Output truncates safely. */
int vsnprintf(char *buffer, size_t capacity, const char *format, va_list args);
int snprintf(char *buffer, size_t capacity, const char *format, ...) __attribute__((format(printf, 3, 4)));
int vprintf(const char *format, va_list args);
int printf(const char *format, ...) __attribute__((format(printf, 1, 2)));
int puts(const char *s);
int putchar(int c);
typedef struct uos_file FILE;
extern FILE *const stdin, *const stdout, *const stderr;
#define EOF (-1)
#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2
FILE *fopen(const char *path, const char *mode);
int fclose(FILE *file);
int fflush(FILE *file);
int fseek(FILE *file, long offset, int whence);
long ftell(FILE *file);
int vfprintf(FILE *file, const char *format, va_list args);
int fprintf(FILE *file, const char *format, ...) __attribute__((format(printf, 2, 3)));
int vsscanf(const char *input, const char *format, va_list args);
int sscanf(const char *input, const char *format, ...) __attribute__((format(scanf, 2, 3)));
size_t fread(void *buffer, size_t size, size_t count, FILE *file);
size_t fwrite(const void *buffer, size_t size, size_t count, FILE *file);
char *fgets(char *buffer, int capacity, FILE *file);
int fputs(const char *text, FILE *file);
int feof(FILE *file);
int ferror(FILE *file);
void clearerr(FILE *file);
#ifdef __cplusplus
}
#endif
#endif
