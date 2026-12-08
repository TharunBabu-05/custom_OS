#include <libc.h>
#define COUNT 3 // The array and pointer arithmetic share this bound.

struct point { int x; int y; };
int total(int *values, int count);

int main(void)
{
    struct point p;
    struct point *ref = &p;
    int (*sum)(int *, int) = total;
    int values[COUNT];
    int workspace[2048];
    long span = values + COUNT - values;
    if (span != COUNT) { return 2; }
    ref->x = 10;
    p.y = 14;
    values[0] = p.x;
    *(values + 1) = ref->y;
    values[2] = 18;
    workspace[2047] = sum(values, COUNT);
    if (memcmp("abc", "abd", 3) >= 0 || memcmp("abc", "abc", 3) != 0) { return 4; }
    switch (workspace[2047]) {
    case 40 + 2:
        p.x = p.x + 1;
    case 43:
        if (p.x != 11) { return 3; }
        if (puts("Native SDK build OK") < 0) { return 5; }
        break;
    default:
        return 1;
    }
    return 0;
}
