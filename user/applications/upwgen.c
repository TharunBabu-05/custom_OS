/* upwgen [-l LENGTH] [-c CLASSES] [-B] [-n COUNT] [-e]
 * upwgen -p WORDS [-s SEPARATOR] [-n COUNT] [-e]            (task 710)
 * Passwords from the system random source: CLASSES is any of l (lower
 * case), u (upper case), d (digits) and s (symbols), "lud" by default,
 * and every chosen class appears. -B leaves out ambiguous characters.
 * -p makes passphrases from a built-in list of 256 words. -e prints the
 * entropy of each in bits. Values are drawn without modulo bias. */
#include "libc.h"
#include "pwgen.h"
#include "user.h"

static bool system_random(void *context, void *buffer, size_t bytes)
{
    (void)context;
    return uos_random(buffer, bytes) == 0;
}

static int usage(void)
{
    uos_puts(
        "Usage: upwgen [-l LENGTH] [-c luds] [-B] [-n COUNT] [-e]\n"
        "       upwgen -p WORDS [-s SEPARATOR] [-n COUNT] [-e]\n");
    return 2;
}

int app_main(void)
{
    int64_t argc = uos_argc();
    unsigned length = 16, count = 1, words = 0, classes = PW_LOWER | PW_UPPER | PW_DIGIT;
    bool unambiguous = false, entropy = false, length_set = false, classes_set = false;
    char arg[32], separator[16] = "-";
    bool separator_set = false;
    for (unsigned at = 1; at < argc; ++at) {
        if (uos_arg(at, arg, sizeof(arg)) <= 0) { return usage(); }
        bool value = at + 1 < argc;
        if (!strcmp(arg, "-B")) {
            unambiguous = true;
        } else if (!strcmp(arg, "-e")) {
            entropy = true;
        } else if (!strcmp(arg, "-l") && value) {
            if (uos_arg(++at, arg, sizeof(arg)) <= 0 || !app_args_uint(arg, PW_LENGTH_MAX, &length) || !length) {
                return usage();
            }
            length_set = true;
        } else if (!strcmp(arg, "-n") && value) {
            if (uos_arg(++at, arg, sizeof(arg)) <= 0 || !app_args_uint(arg, 1000, &count) || !count) { return usage(); }
        } else if (!strcmp(arg, "-p") && value) {
            if (uos_arg(++at, arg, sizeof(arg)) <= 0 || !app_args_uint(arg, PW_WORDS_MAX, &words) || !words) {
                return usage();
            }
        } else if (!strcmp(arg, "-s") && value) {
            if (uos_arg(++at, separator, sizeof(separator)) < 0) { return usage(); }
            separator_set = true;
        } else if (!strcmp(arg, "-c") && value) {
            if (uos_arg(++at, arg, sizeof(arg)) <= 0) { return usage(); }
            classes = 0;
            for (const char *c = arg; *c; ++c) {
                const char *letters = "luds", *found = strchr(letters, *c);
                if (!found || classes & 1u << (found - letters)) { return usage(); }
                classes |= 1u << (found - letters);
            }
            classes_set = true;
        } else {
            return usage();
        }
    }
    /* Password options and passphrase options do not mix. */
    if (words ? length_set || classes_set || unambiguous : separator_set) { return usage(); }
    struct pw_alphabet alphabet;
    uint64_t bits = 0;
    if (words) {
        (void)pw_passphrase_bits(words, &bits);
    } else if (!pw_alphabet(&alphabet, classes, unambiguous) || !pw_password_bits(&alphabet, length, &bits)) {
        uos_puts("upwgen: LENGTH must be at least the number of classes\n");
        return 2;
    }
    struct pw_source source;
    pw_source_init(&source, system_random, NULL);
    static char out[PW_WORDS_MAX * (8 + sizeof(separator)) + PW_LENGTH_MAX + 2];
    int status = 0;
    for (unsigned i = 0; i < count && !status; ++i) {
        bool ok = words ? pw_passphrase(&source, words, separator, out, sizeof(out) - 1)
                        : pw_password(&source, &alphabet, length, out);
        size_t n = strlen(out);
        out[n] = '\n';
        if (!ok) {
            uos_puts("upwgen: the random source failed\n");
            status = 1;
        } else if (uos_write(out, n + 1) != (int64_t)(n + 1)) {
            status = 1;
        }
    }
    memset(out, 0, sizeof(out));
    memset(&source, 0, sizeof(source));
    if (!status && entropy) {
        char text[24];
        pw_format_bits(bits, text);
        printf("entropy: %s bits\n", text);
    }
    return status;
}
