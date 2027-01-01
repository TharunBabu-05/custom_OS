/* ulife (task 671): known patterns behave as Life's theory says. */
#include "life.h"
#include <stdio.h>
#include <string.h>

static struct life a, b;
static unsigned failed, total;
static void check(const char *name, bool ok)
{
    ++total;
    if (!ok) {
        printf("FAIL %s\n", name);
        ++failed;
    }
}
static bool same_shifted(const struct life *x, const struct life *y, int dx, int dy)
{
    for (unsigned j = 0; j < x->height; ++j) {
        for (unsigned i = 0; i < x->width; ++i) {
            unsigned si = (i + x->width - (unsigned)dx) % x->width, sj = (j + x->height - (unsigned)dy) % x->height;
            if (life_get(x, i, j) != life_get(y, si, sj)) { return false; }
        }
    }
    return true;
}
/* Loads an RLE pattern on a fresh board and checks it returns after period steps (not sooner). */
static void period(const char *name, const char *rle, unsigned size, unsigned expected)
{
    a.birth = a.survive = 0;
    life_init(&a, size, size, false);
    /* Away from the edges, so a bounded board does not clip the oscillation. */
    bool ok = life_load_rle(&a, rle, strlen(rle), size / 3, size / 3);
    b = a;
    unsigned found = 0;
    for (unsigned g = 1; ok && g <= 20 && !found; ++g) {
        life_step(&a);
        if (!memcmp(a.cells, b.cells, sizeof(a.cells))) { found = g; }
    }
    check(name, ok && found == expected);
}

int main(void)
{
    check("rule B3/S23", life_rule(&a, "B3/S23") && a.birth == 8 && a.survive == 12);
    check("rule s23/b36", life_rule(&a, "s23/b36") && a.birth == (8 | 64) && a.survive == 12);
    check("rule bad", !life_rule(&a, "B9/S23") && !life_rule(&a, "B3") && !life_rule(&a, "X3/S2"));
    /* A glider on a torus returns shifted one cell down and right after 4 generations. */
    a.birth = a.survive = 0;
    life_init(&a, 16, 16, true);
    const char *glider = "#N Glider\nx = 3, y = 3, rule = B3/S23\nbo$2bo$3o!";
    check("glider loads", life_load_rle(&a, glider, strlen(glider), 5, 5) && life_population(&a) == 5);
    b = a;
    for (int g = 0; g < 4; ++g) { life_step(&a); }
    check("glider moves (1,1) in 4", same_shifted(&a, &b, 1, 1) && life_population(&a) == 5);
    for (int g = 0; g < 60; ++g) { life_step(&a); }
    check("glider wraps", same_shifted(&a, &b, 16, 16) && life_population(&a) == 5);
    period("blinker", "3o!", 8, 2);
    period("toad", "b3o$3o!", 8, 2);
    period("beacon", "2o$2o$2b2o$2b2o!", 10, 2);
    period(
        "pulsar",
        "2b3o3b3o2b2$o4bobo4bo$o4bobo4bo$o4bobo4bo$2b3o3b3o2b2$2b3o3b3o2b$o4bobo4bo$o4bobo4bo$o4bobo4bo2$2b3o3b3o!", 20,
        3);
    period("block", "2o$2o!", 6, 1);
    period("pentadecathlon", "2bo4bo2b$2ob4ob2o$2bo4bo!", 24, 15);
    /* Bounded boards lose a glider at the edge; an unterminated pattern is refused. */
    a.birth = a.survive = 0;
    life_init(&a, 6, 6, false);
    check("bounded", life_load_rle(&a, "bo$2bo$3o!", 10, 2, 2));
    for (int g = 0; g < 20; ++g) { life_step(&a); }
    check("glider stops at the edge", life_population(&a) == 4); /* it ends as a block */
    check("unterminated", !life_load_rle(&a, "bo$2bo", 6, 0, 0));
    check("outside", !life_load_rle(&a, "10o!", 4, 0, 0));
    if (failed) {
        printf("%u of %u cases failed\n", failed, total);
        return 1;
    }
    printf("PASS: %u Life cases (rules, glider travel and wrap, oscillator periods, edges, RLE errors).\n", total);
    return 0;
}
