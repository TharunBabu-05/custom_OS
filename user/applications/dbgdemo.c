/* A small program for source-level debugging with udbg (task 605). It is
 * built with -g -O0 and keeps its DWARF sections. */
#include "user.h"
#include "libc.h"

struct point {
    int x, y;
};
int counter;
static const char greeting[] = "dbgdemo";

static int square(int value)
{
    int result = value * value;
    return result;
}

static long sum_squares(int limit, struct point *where)
{
    long total = 0;
    for (int i = 1; i <= limit; ++i) {
        total += square(i);
        counter = (int)total;
    }
    where->x = limit;
    where->y = (int)total;
    return total;
}

int app_main(void)
{
    struct point spot = {0, 0};
    unsigned char letter = (unsigned char)greeting[0];
    long total = sum_squares(3, &spot);
    printf("%s total=%ld x=%d y=%d letter=%c\n", greeting, total, spot.x, spot.y, letter);
    return total == 14 ? 0 : 1;
}
