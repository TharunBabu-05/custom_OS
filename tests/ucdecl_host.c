/* ucdecl (task 706): 30 declarations explained in English and written back
 * as C. The English comes from independent descriptions: K&R 2nd edition
 * section 5.12 (dcl's output), the C11 standard's examples in 6.7.6.3, the
 * cdecl manual, and the plan's own example, put in cdecl's wording. */
#include "cdecl.h"
#include <stdio.h>
#include <string.h>

static char output[2048];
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

static unsigned failed, total;
static void expect(bool ok, const char *name)
{
    ++total;
    if (!ok) {
        printf("FAIL %s\n", name);
        ++failed;
    }
}

static const struct {
    const char *c, *english;
} cases[] = {
    /* K&R 5.12 */
    {"char **argv", "declare argv as pointer to pointer to char"},
    {"int (*daytab)[13]", "declare daytab as pointer to array 13 of int"},
    {"int *daytab[13]", "declare daytab as array 13 of pointer to int"},
    {"void *comp()", "declare comp as function returning pointer to void"},
    {"void (*comp)()", "declare comp as pointer to function returning void"},
    {"char (*(*x())[])()", "declare x as function returning pointer to array of pointer to function returning char"},
    {"char (*(*x[3])())[5]", "declare x as array 3 of pointer to function returning pointer to array 5 of char"},
    /* The plan's example */
    {"char *(*f)(int)", "declare f as pointer to function (int) returning pointer to char"},
    /* C11 6.7.6.3 examples 3 and 4, and signal from 7.14.1.1 */
    {"int (*apfi[3])(int *x, int *y)",
     "declare apfi as array 3 of pointer to function (x as pointer to int, y as pointer to int) returning int"},
    {"int (*fpfi(int (*)(long), int))(int, ...)",
     "declare fpfi as function (pointer to function (long) returning int, int) returning pointer to function (int, "
     "...) returning int"},
    {"void (*signal(int sig, void (*func)(int)))(int)",
     "declare signal as function (sig as int, func as pointer to function (int) returning void) returning pointer to "
     "function (int) returning void"},
    /* The cdecl manual */
    {"char *(*fptab[])()", "declare fptab as array of pointer to function returning pointer to char"},
    /* Qualifiers and storage classes */
    {"const char *p", "declare p as pointer to const char"},
    {"char *const p", "declare p as const pointer to char"},
    {"const int *const *volatile q", "declare q as volatile pointer to const pointer to const int"},
    {"static int counter", "declare counter as static int"},
    {"extern unsigned long int total[]", "declare total as extern array of unsigned long int"},
    {"register char *restrict src", "declare src as register restrict pointer to char"},
    {"volatile unsigned char *const port", "declare port as const pointer to volatile unsigned char"},
    /* Functions and parameters */
    {"int f(void)", "declare f as function (void) returning int"},
    {"int printf(const char *format, ...)",
     "declare printf as function (format as pointer to const char, ...) returning int"},
    {"size_t strlen(const char *s)", "declare strlen as function (s as pointer to const char) returning size_t"},
    {"void qsort(void *base, size_t n, size_t size, int (*compare)(const void *, const void *))",
     "declare qsort as function (base as pointer to void, n as size_t, size as size_t, compare as pointer to function "
     "(pointer to const void, pointer to const void) returning int) returning void"},
    {"void (*handlers[8])(int signal)",
     "declare handlers as array 8 of pointer to function (signal as int) returning void"},
    {"int *(*(*cb)(int))(char *)",
     "declare cb as pointer to function (int) returning pointer to function (pointer to char) returning pointer to int"},
    {"double (*(*pf)(int))[10]", "declare pf as pointer to function (int) returning pointer to array 10 of double"},
    /* Tagged types and arrays of arrays */
    {"struct node *next", "declare next as pointer to struct node"},
    {"union value (*get)(void)", "declare get as pointer to function (void) returning union value"},
    {"enum color palette[16]", "declare palette as array 16 of enum color"},
    {"int matrix[3][4]", "declare matrix as array 3 of array 4 of int"},
};

static bool explain(const char *c, const char **error)
{
    used = 0;
    output[0] = 0;
    return cd_explain(c, strlen(c), collect, NULL, error);
}
static bool declare(const char *english, const char **error)
{
    used = 0;
    output[0] = 0;
    return cd_declare(english, strlen(english), collect, NULL, error);
}

/* Writes every declaration as C, each in its own block, for the C compiler
 * to check (scripts/test-ucdecl.ps1). */
static FILE *compile;

static void check_cases(void)
{
    unsigned explained = 0, declared = 0;
    if (compile) {
        fputs(
            "typedef __SIZE_TYPE__ size_t;\nstruct node;\nunion value;\nenum color { RED };\nvoid all(void);\n"
            "void all(void)\n{\n",
            compile);
    }
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        const char *error = "";
        if (explain(cases[i].c, &error) && !strcmp(output, cases[i].english)) {
            ++explained;
        } else {
            printf("  explain %s\n    got  [%s] %s\n    want [%s]\n", cases[i].c, output, error, cases[i].english);
        }
        if (declare(cases[i].english, &error) && !strcmp(output, cases[i].c)) {
            ++declared;
            /* Block scope: an array of unknown size must be extern there. */
            bool unsized = strstr(cases[i].english, " as array of ") != NULL;
            if (compile) { fprintf(compile, "    {\n        %s%s;\n    }\n", unsized ? "extern " : "", output); }
        } else {
            printf("  declare %s\n    got  [%s] %s\n    want [%s]\n", cases[i].english, output, error, cases[i].c);
        }
    }
    if (compile) {
        fputs("}\n", compile);
        fclose(compile);
    }
    printf(
        "%u declarations: %u explained, %u declared back\n", (unsigned)(sizeof(cases) / sizeof(cases[0])), explained,
        declared);
    expect(sizeof(cases) / sizeof(cases[0]) == 30 && explained == 30 && declared == 30, "30 round trips");
}

static void check_forms(void)
{
    const char *error;
    /* Other spellings of C come back canonical. */
    static const char *const forms[][2] = {
        {"char const*p;", "const char *p"}, {"  int*  (  *  f  )  (  void  )  ", "int *(*f)(void)"},
        {"unsigned x", "unsigned x"},       {"int volatile const *restrict r", "const volatile int *restrict r"},
        {"int (*)(long)", "int (*)(long)"},
    };
    bool ok = true;
    for (size_t i = 0; i < sizeof(forms) / sizeof(forms[0]); ++i) {
        char english[512];
        if (!explain(forms[i][0], &error)) {
            ok = false;
            continue;
        }
        strcpy(english, output);
        if (!declare(english, &error) || strcmp(output, forms[i][1])) {
            printf("  %s -> %s -> %s\n", forms[i][0], english, output);
            ok = false;
        }
    }
    expect(ok, "canonical forms");
    expect(
        explain("int (*)(long)", &error) && !strcmp(output, "pointer to function (long) returning int"),
        "a type without a name");
    expect(
        declare("pointer to array 4 of const char", &error) && !strcmp(output, "const char (*)[4]"), "an English type");
    used = 0;
    const char *line = "  explain char *argv[]  \r";
    bool a = cd_command(line, strlen(line), collect, NULL, &error);
    line = "declare p as pointer to int";
    bool b = cd_command(line, strlen(line), collect, NULL, &error);
    expect(a && b && !strcmp(output, "declare argv as array of pointer to char\nint *p\n"), "commands");
}

static void check_errors(void)
{
    static const struct {
        const char *text, *error;
        bool english;
    } bad[] = {
        {"int f()[3]", "function returning array is not allowed", false},
        {"int f()()", "function returning function is not allowed", false},
        {"int a[3]()", "array of functions is not allowed", false},
        {"void v[2]", "array of void is not allowed", false},
        {"int g(void, int)", "void must be the only parameter", false},
        {"int h(...)", "'...' needs a parameter before it", false},
        {"int (*p", "')' expected", false},
        {"int a[3", "']' expected", false},
        {"static extern int x", "two storage classes", false},
        {"*p", "type expected", false},
        {"int x y", "unexpected text", false},
        {"int x @", "unexpected character", false},
        {"declare x as array of function returning int", "array of functions is not allowed", true},
        {"declare p pointer to int", "'as' expected", true},
        {"declare f as function (int returning int", "',' or ')' expected", true},
        {"declare q as pointer int", "'to' expected after 'pointer'", true},
        {"declare as int", "name expected", true},
        {"declare r as array x", "'of' expected after 'array'", true},
    };
    bool ok = true;
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        const char *error = "";
        bool accepted = bad[i].english ? declare(bad[i].text, &error) : explain(bad[i].text, &error);
        if (accepted || strcmp(error, bad[i].error)) {
            printf("  %s: accepted %d, error [%s], want [%s]\n", bad[i].text, accepted, error, bad[i].error);
            ok = false;
        }
    }
    expect(ok, "errors");
    /* Deep nesting is refused, not recursed into without bound. */
    static char deep[4096];
    size_t n = (size_t)sprintf(deep, "int ");
    for (int i = 0; i < 200; ++i) { deep[n++] = '('; }
    deep[n++] = 'x';
    for (int i = 0; i < 200; ++i) { deep[n++] = ')'; }
    const char *error = "";
    expect(!cd_explain(deep, n, collect, NULL, &error) && !strcmp(error, "declaration nested too deeply"), "depth");
}

int main(int argc, char **argv)
{
    if (argc > 1 && !(compile = fopen(argv[1], "w"))) { return 2; }
    check_cases();
    check_forms();
    check_errors();
    printf("%u of %u ucdecl cases passed\n", total - failed, total);
    return failed != 0;
}
