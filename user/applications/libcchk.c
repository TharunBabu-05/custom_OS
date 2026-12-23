/* Acceptance check for the EL0 C library subset (user/runtime/libc.c).
 * Segmented layout: uses initialized and zero-filled writable globals. */
#include "libc.h"
#include "user.h"
#include <math.h>
#include <regex.h>
#include <setjmp.h>
#include <time.h>

static unsigned failures;
static unsigned checks;
static int initialized = 7;
static const char *const banner = "libcchk";

static void expect(bool good, const char *what)
{
    ++checks;
    if (!good) {
        ++failures;
        printf("FAIL: %s\n", what);
    }
}
static void expect_format(const char *got, const char *want)
{
    ++checks;
    if (strcmp(got, want)) {
        ++failures;
        printf("FAIL: format got [%s] want [%s]\n", got, want);
    }
}
static int compare_int(const void *a, const void *b)
{
    int x = *(const int *)a, y = *(const int *)b;
    return x < y ? -1 : x > y;
}

static bool check_bulk_memory(void)
{
    _Alignas(16) unsigned char source[288], target[288];
    for (size_t i = 0; i < sizeof(source); ++i) { source[i] = (unsigned char)(i * 29 + 3); }
    if (memset(target, 0xa5, sizeof(target)) != target || memcpy(target + 16, source + 16, 231) != target + 16) {
        return false;
    }
    for (size_t i = 0; i < sizeof(target); ++i) {
        if (target[i] != (i >= 16 && i < 247 ? source[i] : 0xa5)) { return false; }
    }
    if (memset(target + 32, 0x16f, 207) != target + 32) { return false; }
    for (size_t i = 0; i < sizeof(target); ++i) {
        unsigned char expected = i >= 32 && i < 239 ? 0x6f : i >= 16 && i < 247 ? source[i] : 0xa5;
        if (target[i] != expected) { return false; }
    }
    if (memcpy(target + 1, source + 3, 257) != target + 1 || memcmp(target + 1, source + 3, 257) || target[0] != 0xa5 ||
        target[258] != 0xa5) {
        return false;
    }
    return memset(target + 1, 0, 0) == target + 1 && target[1] == source[3];
}

static bool check_streams(void)
{
    static const char path[] = "/tmp/libcchk-stream";
    char block[520];
    memset(block, 'x', sizeof(block));
    block[515] = '\n';
    if (fopen(path, "q") || fopen("/boot/HELLO.ELF", "w")) { return false; }
    FILE *file = fopen(path, "wb");
    if (!file) { return false; }
    bool ok = fwrite(block, 4, 130, file) == 130 && !ferror(file);
    if (fclose(file)) { ok = false; }
    file = fopen(path, "a");
    if (!file) { return false; }
    if (fputs("done\n", file) || ferror(file)) { ok = false; }
    if (fclose(file)) { ok = false; }
    file = fopen(path, "rb");
    if (!file) { return false; }
    if (!fgets(block, sizeof(block), file) || strlen(block) != 516 || block[515] != '\n') { ok = false; }
    if (fread(block, 2, 4, file) != 4 || memcmp(block, "xxxxdone", 8)) { ok = false; }
    if (!fgets(block, sizeof(block), file) || strcmp(block, "\n") || feof(file)) { ok = false; }
    if (fgets(block, sizeof(block), file) || !feof(file) || ferror(file)) { ok = false; }
    if (fwrite(block, 1, 1, file) || !ferror(file)) { ok = false; }
    clearerr(file);
    if (feof(file) || ferror(file)) { ok = false; }
    if (fclose(file)) { ok = false; }
    return !uos_remove(path, false) && ok;
}
static bool check_runtime(void)
{
    FILE *file = fopen("/tmp/runtime-check", "w+");
    if (!file) { return false; }
    char word[8] = {0};
    bool good = fprintf(file, "%s %d", "hello", 9) == 7 && ftell(file) == 7 && !fseek(file, 0, SEEK_SET) &&
        fread(word, 1, 2, file) == 2 && ftell(file) == 2 && !fseek(file, 1, SEEK_CUR) && fread(word, 1, 4, file) == 4 &&
        !memcmp(word, "lo 9", 4);
    if (fclose(file) || uos_remove("/tmp/runtime-check", false)) { good = false; }
    int integer, used = 0;
    unsigned hex;
    double decimal;
    good = good && sscanf("-7 ff 1.25e1 token", "%d %x %lf %5s%n", &integer, &hex, &decimal, word, &used) == 4 &&
        integer == -7 && hex == 255 && decimal == 12.5 && !strcmp(word, "token") && used == 18;
    time_t epoch = -1;
    struct tm date;
    char formatted[32];
    good = good && gmtime_r(&epoch, &date) == &date && mktime(&date) == -1 &&
        strftime(formatted, sizeof(formatted), "%F %T %Z", &date) == 23 &&
        !strcmp(formatted, "1969-12-31 23:59:59 UTC");
    jmp_buf jump;
    int code = setjmp(jump);
    if (!code) { longjmp(jump, 7); }
    volatile double angle = 1.5707963267948966, four = 4;
    good =
        good && code == 7 && sqrt(four) == 2 && sin(angle) > 0.99999999999 && cos(angle) < 1e-11 && cos(angle) > -1e-11;
    regex_t regex;
    if (regcomp(&regex, "^(ab|[0-9])+z?$", REG_EXTENDED | REG_ICASE)) { return false; }
    regmatch_t match;
    good = good && !regexec(&regex, "aB19Z", 1, &match, 0) && !match.rm_so && match.rm_eo == 5 &&
        regexec(&regex, "aBxx", 0, NULL, 0) == REG_NOMATCH;
    regfree(&regex);
    return good;
}

int app_main(void)
{
    char mode[16];
    if (uos_argc() == 2 && uos_arg(1, mode, sizeof(mode)) > 0 && !strcmp(mode, "trace")) {
        const char *flag = getenv("UOS_MALLOC_TRACE");
        if (!flag || strcmp(flag, "1")) { return 2; }
        unsigned char *guarded = malloc(17), *leaked = malloc(43);
        if (!guarded || !leaked) { return 1; }
        volatile unsigned char *test = guarded;
        test[17] = 0x22;
        free(guarded);
        free(guarded);
        leaked[42] = 7;
        volatile unsigned char observed = leaked[42];
        return observed == 7 ? 0 : 1;
    }
    char out[96];
    expect(initialized == 7 && !checks && !failures, "initialized and zeroed globals");
    initialized += 1;
    /* Integers, widths, flags, precision and length modifiers. */
    snprintf(out, sizeof(out), "%d|%5d|%-5d|%05d|%+d|% d", 42, 42, 42, 42, 42, 42);
    expect_format(out, "42|   42|42   |00042|+42| 42");
    snprintf(out, sizeof(out), "%d %i %.3d %.0d", -7, -2147483647 - 1, 5, 0);
    expect_format(out, "-7 -2147483648 005 ");
    snprintf(out, sizeof(out), "%u %x %X %#x %o %#o", 4000000000u, 255u, 255u, 255u, 8u, 8u);
    expect_format(out, "4000000000 ff FF 0xff 10 010");
    snprintf(
        out, sizeof(out), "%lld %llu %zu %ld", -9223372036854775807LL - 1, 18446744073709551615ULL, (size_t)12345, -1L);
    expect_format(out, "-9223372036854775808 18446744073709551615 12345 -1");
    snprintf(out, sizeof(out), "%hhd %hu %*d|%-*d|", (signed char)-3, (unsigned short)65535, 4, 7, 3, 1);
    expect_format(out, "-3 65535    7|1  |");
    snprintf(out, sizeof(out), "%s|%8s|%-8s|%.2s|%c|%%", banner, "ab", "ab", "xyz", 'Q');
    expect_format(out, "libcchk|      ab|ab      |xy|Q|%");
    snprintf(out, sizeof(out), "%p", (void *)0x2000001000ULL);
    expect_format(out, "0x2000001000");
    /* Floating point: fixed and exponent notation, rounding and specials. */
    snprintf(out, sizeof(out), "%f %.3f %.0f %8.2f %-8.1f|", 3.25, 3.14159, 2.75, -1.005, 0.3);
    expect_format(out, "3.250000 3.142 3    -1.00 0.3     |");
    snprintf(out, sizeof(out), "%e %.2E %+.1f %010.3f", 12345.678, 0.000123, 7.0, -2.5);
    expect_format(out, "1.234568e+04 1.23E-04 +7.0 -00002.500");
    volatile double zero = 0.0;
    snprintf(out, sizeof(out), "%f %f %F", 1.0 / zero, -1.0 / zero, zero / zero);
    expect_format(out, "inf -inf NAN");
    /* Truncation always terminates and reports the full length. */
    int full = snprintf(out, 6, "%s", "truncated");
    expect(full == 9 && !strcmp(out, "trunc"), "snprintf truncation");
    /* Parsing. */
    char *end;
    expect(strtol("  -0x1fZ", &end, 0) == -31 && *end == 'Z', "strtol hex prefix");
    expect(
        strtol("0755", NULL, 0) == 493 && strtol("101", NULL, 2) == 5 && strtol("zz", NULL, 36) == 1295,
        "strtol bases");
    expect(strtoll("99999999999999999999", NULL, 10) == 9223372036854775807LL, "strtoll saturates");
    expect(strtoll("-9223372036854775808", NULL, 10) == INT64_MIN, "signed minimum parses exactly");
    expect(strtoul("-1", NULL, 10) == ~0UL && atoi("  +12abc") == 12, "strtoul and atoi");
    expect(strtol("abc", &end, 10) == 0 && !strcmp(end, "abc"), "strtol no digits");
    /* Strings and ctype. */
    char text[32];
    strcpy(text, "Hello");
    strcat(text, ", OurOS");
    expect(!strcmp(text, "Hello, OurOS") && strlen(text) == 12, "strcpy strcat strlen");
    char small[6];
    memset(small, 'x', sizeof(small));
    expect(
        strlcpy(small, "Hello, OurOS", sizeof(small)) == 12 && !strcmp(small, "Hello") &&
            strlcpy(small, "ok", sizeof(small)) == 2 && !strcmp(small, "ok") && strlcpy(small, "zz", 0) == 2 &&
            !strcmp(small, "ok"),
        "strlcpy truncates, terminates and reports the source length");
    expect(
        strstr(text, "Our") == text + 7 && strchr(text, 'l') == text + 2 && strrchr(text, 'l') == text + 3,
        "strstr strchr strrchr");
    expect(strncmp("abcd", "abcz", 3) == 0 && strcmp("a", "b") < 0 && memcmp("xy", "xz", 2) < 0, "comparisons");
    expect(strspn("aabbc", "ab") == 4 && strcspn("hello world", " ") == 5, "strspn strcspn");
    memmove(text + 1, text, 5);
    expect(!memcmp(text, "HHello", 6), "memmove overlap");
    expect(toupper('q') == 'Q' && isspace('\t') && !isalpha('3') && isxdigit('F') && ispunct('!'), "ctype");
    /* Sorting and searching. */
    int values[200];
    for (int i = 0; i < 200; ++i) { values[i] = (int)((i * 7919u + 13u) % 1000u) - 500; }
    qsort(values, 200, sizeof(values[0]), compare_int);
    bool sorted = true;
    for (int i = 1; i < 200; ++i) {
        if (values[i - 1] > values[i]) { sorted = false; }
    }
    int key = values[123];
    expect(sorted && bsearch(&key, values, 200, sizeof(int), compare_int) != NULL, "qsort and bsearch");
    /* Heap: many blocks, growth with preserved contents, then release. */
    /* Sized for the 64 KiB per-process heap quota. */
    char *blocks[24];
    bool heap_ok = true;
    for (int i = 0; i < 24; ++i) {
        blocks[i] = malloc((size_t)(16 + i * 37));
        if (!blocks[i]) {
            heap_ok = false;
            break;
        }
        memset(blocks[i], i, (size_t)(16 + i * 37));
    }
    for (int i = 0; heap_ok && i < 24; i += 2) {
        char *grown = realloc(blocks[i], (size_t)(1500 + i));
        if (!grown || grown[0] != (char)i || grown[15] != (char)i) {
            heap_ok = false;
            break;
        }
        blocks[i] = grown;
    }
    for (int i = 0; i < 24; ++i) { free(blocks[i]); }
    char *copy = strdup("duplicate");
    expect(heap_ok && copy && !strcmp(copy, "duplicate"), "malloc realloc free strdup");
    free(copy);
    int *zeroed = calloc(64, sizeof(int));
    bool clear = zeroed != NULL;
    for (int i = 0; clear && i < 64; ++i) {
        if (zeroed[i]) { clear = false; }
    }
    expect(clear, "calloc zero fill");
    free(zeroed);
    /* printf longer than its stack buffer falls back to the heap. */
    char *wide = malloc(700);
    if (wide) {
        memset(wide, '=', 699);
        wide[699] = 0;
    }
    int printed = wide ? printf("%s\n", wide) : -1;
    expect(printed == 700, "long printf");
    free(wide);
    expect(check_streams(), "buffered file reads, write/append, EOF and error state");
    expect(check_bulk_memory(), "aligned bulk memory, unaligned fallback, exact tails and guards");
    expect(check_runtime(), "buffered seek, scanning, UTC calendar, jump state, FP math and regex");
    if (failures) {
        printf("FAIL: libc %u of %u checks failed\n", failures, checks);
        return 1;
    }
    printf("PASS: libc formatting, parsing, strings, ctype, qsort/bsearch and heap (%u checks).\n", checks);
    puts("PASS: libc file streams.");
    puts("PASS: libc bulk memory, unaligned fallback and guards.");
    puts("PASS: buffered stdio, sscanf, UTC time, setjmp, math and regular expressions.");
    return 0;
}
