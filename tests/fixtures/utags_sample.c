/* utags sample (task 687): declarations a tags scanner must get right. It is
 * not part of OurOS; tests/utags_host.c checks its tags against Clang's. */
/* clang-format off */
#ifndef UTAGS_SAMPLE_H
#define UTAGS_SAMPLE_H
#include <stdbool.h>
#include <stddef.h>
#define SQUARE(x) ((x) * (x))
#  define INDENTED 1
#define LONG_MACRO(a, b) \
    do { (void)(a); (void)(b); } while (0)
#define QUOTED "/* not a comment" /* a comment */
#if 0
int hidden_function(void) { return 0; }
#define HIDDEN 1
#else
#define SHOWN 2
#endif
struct point { int x, y; };
struct point origin_of(void);
struct outer {
    struct inner { int value; } inner;
    union { int a; float b; } anonymous;
    enum nested_mode { MODE_A, MODE_B = 4 } mode;
};
union number { int i; double d; };
typedef union number number_t, *number_p;
typedef struct { int w, h; } size2;
typedef struct link link;
struct link { link *next; };
struct __attribute__((packed)) packed_header { char tag; int size; };
typedef int (*compare_fn)(const void *, const void *);
typedef char name_buffer[32];
typedef void handler_fn(int signal);
typedef bool (*visit)(const char *path, void *context);
enum color { RED, GREEN = 2, BLUE = SQUARE(2), };
enum { ANON_ONE, ANON_TWO };
static const char *const words[] = { "a{", "}b", "/*", "c//" };
static struct point corner = { 1, 2 };
int counter = 0, limits[2] = { 0, 1 };
static int
split_definition(int a,
                 int b)
{
    struct local_only { int z; } z = { a };
    enum { LOCAL_VALUE = 3 };
    return z.z + b + LOCAL_VALUE + corner.x + (words[0][0] == 'a');
}
void (*signal_like(int number, void (*action)(int)))(int)
{
    (void)number;
    return action;
}
__attribute__((unused)) static int attributed(void) { return '}'; }
int prototype_only(int, char *);
static inline size_t strange_comment(/* ) { */ size_t n) { return n; } // int fake(void) {}
char (*(*deep(void))[4])(void) { return 0; }
#endif
