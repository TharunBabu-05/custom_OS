/* ukdf pbkdf2 PASSWORD SALT ITERATIONS [BYTES]
 * ukdf scrypt PASSWORD SALT N R P [BYTES]  (task 678)
 * Derives a key with PBKDF2-HMAC-SHA-256 or scrypt and prints it in hex.
 * BYTES defaults to 32 and is at most 256. scrypt's work area of
 * 128*R*(N+P+2) bytes is an anonymous mapping of at most 32 MiB. */
#include "app_args.h"
#include "kdf.h"
#include "libc.h"
#include "text_io.h"

enum { KEY_MAX = 256, WORK_MAX = 32 << 20 };

static int usage(void)
{
    uos_puts(
        "Usage: ukdf pbkdf2 PASSWORD SALT ITERATIONS [BYTES]\n"
        "       ukdf scrypt PASSWORD SALT N R P [BYTES]\n");
    return 2;
}

static bool number(unsigned at, unsigned limit, unsigned *value)
{
    char text[16];
    int64_t n = uos_arg(at, text, sizeof(text));
    return n > 0 && app_args_uint(text, limit, value);
}

static int print_key(const uint8_t *key, size_t bytes)
{
    char hex[2 * KEY_MAX + 1];
    for (size_t i = 0; i < bytes; ++i) {
        hex[2 * i] = "0123456789abcdef"[key[i] >> 4];
        hex[2 * i + 1] = "0123456789abcdef"[key[i] & 15];
    }
    hex[2 * bytes] = '\n';
    return text_write(hex, 2 * bytes + 1) ? 0 : 1;
}

int app_main(void)
{
    int64_t argc = uos_argc();
    char mode[8], password[APP_ARG_BYTES], salt[APP_ARG_BYTES];
    if (argc < 5 || uos_arg(1, mode, sizeof(mode)) <= 0) { return usage(); }
    bool pbkdf2 = !strcmp(mode, "pbkdf2"), scrypt_mode = !strcmp(mode, "scrypt");
    int64_t password_bytes = uos_arg(2, password, sizeof(password)), salt_bytes = uos_arg(3, salt, sizeof(salt));
    unsigned fixed = pbkdf2 ? 5 : 7, bytes = 32;
    if ((!pbkdf2 && !scrypt_mode) || password_bytes < 0 || salt_bytes < 0 || argc < fixed || argc > fixed + 1 ||
        (argc == fixed + 1 && (!number(fixed, KEY_MAX, &bytes) || !bytes))) {
        return usage();
    }
    uint8_t key[KEY_MAX];
    if (pbkdf2) {
        unsigned iterations;
        if (!number(4, 0xffffffffu, &iterations) || !iterations) { return usage(); }
        if (!pbkdf2_sha256(password, (size_t)password_bytes, salt, (size_t)salt_bytes, iterations, key, bytes)) {
            uos_puts("ukdf: PBKDF2 failed\n");
            return 1;
        }
        return print_key(key, bytes);
    }
    unsigned n, r, p;
    if (!number(4, 0xffffffffu, &n) || !number(5, 0xffffffffu, &r) || !number(6, 0xffffffffu, &p)) { return usage(); }
    size_t need = scrypt_work_bytes(n, r, p);
    if (!need) {
        uos_puts("ukdf: N must be a power of two above 1 and below 2^(16R), and R*P below 2^30\n");
        return 2;
    }
    if (need > WORK_MAX) {
        uos_puts("ukdf: scrypt needs more than 32 MiB for these parameters\n");
        return 1;
    }
    int64_t work = uos_mmap(0, need, UOS_READ | UOS_WRITE, UOS_MAP_ANON | UOS_MAP_PRIVATE, 0, 0);
    if (work < 0) {
        uos_puts("ukdf: out of memory\n");
        return 1;
    }
    bool ok = scrypt(
        password, (size_t)password_bytes, salt, (size_t)salt_bytes, n, r, p, (void *)(uintptr_t)work, need, key, bytes);
    uos_munmap((void *)(uintptr_t)work, need);
    if (!ok) {
        uos_puts("ukdf: scrypt failed\n");
        return 1;
    }
    return print_key(key, bytes);
}
