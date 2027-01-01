/* dc (task 670): scripts with GNU dc's integer output. */
#include "dc_engine.h"
#include <stdio.h>
#include <string.h>

static char output[4096];
static size_t used;
static bool collect(void *context, const char *data, size_t bytes)
{
    (void)context;
    if (bytes > sizeof(output) - 1 - used) { return false; }
    memcpy(output + used, data, bytes);
    used += bytes;
    output[used] = 0;
    return true;
}

static struct dc calc;
static unsigned failed, total;
static void expect(const char *script, const char *want)
{
    used = 0;
    output[0] = 0;
    dc_init(&calc, collect, collect, NULL);
    bool ok = dc_run(&calc, script, strlen(script)) && dc_end(&calc);
    ++total;
    if (!ok || strcmp(output, want)) {
        printf("FAIL [%s]: [%s]\n", script, output);
        ++failed;
    }
}

int main(void)
{
    expect("2 3+p", "5\n");
    expect("10 3-p 4*p", "7\n28\n");
    expect("17 5/p 17 5%p", "3\n2\n");
    expect("_17 5/p _17 5%p", "-3\n-2\n");
    expect("17 5~f", "2\n3\n");
    expect("2 100^p", "1267650600228229401496703205376\n");
    expect("4 13 497|p", "445\n");
    expect("1000000 vp 99 vp", "1000\n9\n");
    expect("1 2 3 zp", "3\n");
    expect("5 d*p", "25\n");
    expect("1 2 r - p", "1\n");
    expect("42 sa la la + p", "84\n");
    expect("16o 255p 2o 10p", "FF\n1010\n");
    expect("16i FFp", "255\n");
    expect("Ip Op", "10\n10\n");
    expect("1 2 3 c zp", "0\n");
    expect("5 n 6 p", "56\n");
    expect("3 4 * p q 9 p", "12\n");
    expect("7 # a comment 8\n p", "7\n");
    expect("+", "dc: stack empty\n");
    expect("1 0/", "dc: divide by zero\n");
    expect("_4 v", "dc: square root of negative number\n");
    expect("1.5", "dc: fractions are not supported\n");
    /* 2^300 is 91 digits: GNU dc wraps at 69 digits and a backslash. */
    expect(
        "2 300^p",
        "203703597633448608626844568840937816105146839366593625063614044935438\\\n"
        "1299763336706183397376\n");
    if (failed) {
        printf("%u of %u dc cases failed\n", failed, total);
        return 1;
    }
    printf("PASS: %u dc scripts (arithmetic, radixes, registers, wrapping, errors).\n", total);
    return 0;
}
