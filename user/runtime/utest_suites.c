/* Library suites for utest (task 689); see utest_suites.h. The expected
 * values are those of tests/checksums_host.c (GNU coreutils and the POSIX
 * check value), tests/shuffle_host.c (the xoshiro256** reference code) and
 * tests/look_host.c. */
#include "utest_suites.h"
#include "checksums.h"
#include "look.h"
#include "shuffle.h"

static bool zero_bytes(const void *data, size_t bytes)
{
    const unsigned char *p = data;
    for (size_t i = 0; i < bytes; ++i) {
        if (p[i]) { return false; }
    }
    return true;
}

/* checksums: the fixture is a state already fed "hel". */
static bool checksum_setup(void *fixture)
{
    struct ck_state *s = fixture;
    if (!zero_bytes(s, sizeof(*s))) { return false; }
    ck_init(s);
    ck_update(s, "hel", 3);
    return true;
}
static void checksum_check_value(struct ut_test *t, void *fixture)
{
    (void)fixture;
    struct ck_state s;
    ck_init(&s);
    ck_update(&s, "123456789", 9);
    UT_EQ_UINT(t, ck_posix(&s), 930766865u);
}
static void checksum_hello(struct ut_test *t, void *fixture)
{
    struct ck_state *s = fixture;
    ck_update(s, "lo\n", 3);
    UT_EQ_UINT(t, ck_posix(s), 3015617425u);
    UT_EQ_UINT(t, ck_bsd(s), 36979);
    UT_EQ_UINT(t, ck_sysv(s), 542);
}
static void checksum_empty(struct ut_test *t, void *fixture)
{
    (void)fixture;
    struct ck_state s;
    ck_init(&s);
    UT_EQ_UINT(t, ck_posix(&s), 4294967295u);
    UT_EQ_UINT(t, ck_bsd(&s), 0);
    UT_EQ_UINT(t, ck_sysv(&s), 0);
}
static void checksum_fresh_fixture(struct ut_test *t, void *fixture)
{
    /* The previous case changed its fixture; this one starts from setup. */
    struct ck_state *s = fixture;
    UT_EQ_UINT(t, s->length, 3);
}
static const struct ut_case checksum_cases[] = {
    {"posix_check_value", checksum_check_value},
    {"hello_in_pieces", checksum_hello},
    {"empty_input", checksum_empty},
    {"fixture_is_fresh", checksum_fresh_fixture},
};

/* shuffle */
static void shuffle_reference(struct ut_test *t, void *fixture)
{
    (void)fixture;
    struct sh_random r = {{1, 2, 3, 4}};
    static const uint64_t reference[] = {11520, 0, 1509978240, UINT64_C(1215971899390074240)};
    for (int i = 0; i < 4; ++i) { UT_EQ_UINT(t, sh_next(&r), reference[i]); }
}
static void shuffle_reproducible(struct ut_test *t, void *fixture)
{
    uint32_t *a = fixture, *b = a + 100;
    for (uint32_t i = 0; i < 100; ++i) { a[i] = b[i] = i; }
    struct sh_random r;
    sh_seed(&r, 42);
    sh_shuffle(&r, a, 100);
    sh_seed(&r, 42);
    sh_shuffle(&r, b, 100);
    UT_EQ_MEM(t, a, b, 100 * sizeof(uint32_t));
    bool seen[100] = {0}, moved = false;
    for (uint32_t i = 0; i < 100; ++i) {
        UT_REQUIRE(t, a[i] < 100);
        seen[a[i]] = true;
        moved = moved || a[i] != i;
    }
    bool all = true;
    for (int i = 0; i < 100; ++i) { all = all && seen[i]; }
    UT_CHECK(t, all);
    UT_CHECK(t, moved);
}
static void shuffle_bounded(struct ut_test *t, void *fixture)
{
    (void)fixture;
    struct sh_random r;
    sh_seed(&r, 7);
    unsigned hits[3] = {0};
    for (int i = 0; i < 3000; ++i) {
        uint64_t v = sh_below(&r, 3);
        UT_REQUIRE(t, v < 3);
        ++hits[v];
    }
    for (int i = 0; i < 3; ++i) { UT_CHECK(t, hits[i] > 850 && hits[i] < 1150); }
}
static const struct ut_case shuffle_cases[] = {
    {"xoshiro_reference", shuffle_reference},
    {"reproducible_permutation", shuffle_reproducible},
    {"bounded_draws", shuffle_bounded},
};

/* look: the fixture holds the sorted file and the output. */
struct look_fixture {
    const char *file;
    size_t bytes, used;
    char output[256];
};
static long look_read(void *context, uint64_t offset, char *data, size_t bytes)
{
    struct look_fixture *f = context;
    if (offset >= f->bytes) { return 0; }
    size_t n = f->bytes - offset < bytes ? f->bytes - offset : bytes;
    for (size_t i = 0; i < n; ++i) { data[i] = f->file[offset + i]; }
    return (long)n;
}
static bool look_collect(void *context, const char *data, size_t bytes)
{
    struct look_fixture *f = context;
    if (bytes >= sizeof(f->output) - f->used) { return false; }
    for (size_t i = 0; i < bytes; ++i) { f->output[f->used++] = data[i]; }
    f->output[f->used] = 0;
    return true;
}
static int look_run(struct look_fixture *f, const char *file, const char *key, bool fold, bool dictionary)
{
    f->file = file;
    f->bytes = 0;
    while (file[f->bytes]) { ++f->bytes; }
    return lk_look(look_read, f->bytes, key, fold, dictionary, look_collect, f);
}
static void look_prefix(struct ut_test *t, void *fixture)
{
    UT_EQ_INT(t, look_run(fixture, "ab\nabc\nabd\nb\nba\n", "ab", false, false), 0);
    UT_EQ_STR(t, ((struct look_fixture *)fixture)->output, "ab\nabc\nabd\n");
}
static void look_fold(struct ut_test *t, void *fixture)
{
    UT_EQ_INT(t, look_run(fixture, "Apple\napricot\nBanana\nbanner\nCherry\n", "ban", true, false), 0);
    UT_EQ_STR(t, ((struct look_fixture *)fixture)->output, "Banana\nbanner\n");
}
static void look_dictionary(struct ut_test *t, void *fixture)
{
    UT_EQ_INT(t, look_run(fixture, "co-op\ncoop\ncorn\n", "coo", false, true), 0);
    UT_EQ_STR(t, ((struct look_fixture *)fixture)->output, "co-op\ncoop\n");
}
static void look_absent(struct ut_test *t, void *fixture)
{
    UT_EQ_INT(t, look_run(fixture, "ab\nabc\nb\n", "zz", false, false), 1);
    UT_EQ_UINT(t, ((struct look_fixture *)fixture)->used, 0);
}
static const struct ut_case look_cases[] = {
    {"prefix", look_prefix},
    {"fold", look_fold},
    {"dictionary", look_dictionary},
    {"absent_key", look_absent},
};

const struct ut_suite ut_library_suites[] = {
    {"checksums", sizeof(struct ck_state), checksum_setup, 0, checksum_cases,
     sizeof(checksum_cases) / sizeof(checksum_cases[0])},
    {"shuffle", 200 * sizeof(uint32_t), 0, 0, shuffle_cases, sizeof(shuffle_cases) / sizeof(shuffle_cases[0])},
    {"look", sizeof(struct look_fixture), 0, 0, look_cases, sizeof(look_cases) / sizeof(look_cases[0])},
};
const size_t ut_library_suite_count = sizeof(ut_library_suites) / sizeof(ut_library_suites[0]);
