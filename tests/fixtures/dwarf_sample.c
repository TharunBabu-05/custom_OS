/* Fixture for tests/dwarf_host.c (task 605), built with -g -O0 by
 * scripts/test-dwarf.ps1. The marker comments name the lines it checks. */
struct point {
    int x, y;
};
int counter;

static int square(int value)
{
    /* MARK_EMPTY: a line without code */
    int result = value * value; /* MARK_RESULT */
    return result;
}

static long sum_squares(int limit, struct point *where)
{
    long total = 0;
    for (int i = 1; i <= limit; ++i) {
        total += square(i); /* MARK_LOOP */
        counter = (int)total;
    }
    where->x = limit;
    where->y = (int)total;
    return total;
}

int start(void)
{
    struct point spot = {0, 0};
    unsigned char letter = 'q';
    long total = sum_squares(3, &spot); /* MARK_CALL */
    return (int)total + letter;
}
