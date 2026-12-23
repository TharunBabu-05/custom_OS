/* Original OurOS C library subset. See libc.h for scope and build rules. */
#include "libc.h"
#include "user.h"
#include "allocator.h"
#include "uos_mutex.h"
#include <limits.h>

/* ---- string.h ---- */
int memcmp(const void *a, const void *b, size_t count)
{
    const unsigned char *x = a, *y = b;
    for (size_t i = 0; i < count; ++i) {
        if (x[i] != y[i]) { return x[i] < y[i] ? -1 : 1; }
    }
    return 0;
}
void *memchr(const void *s, int c, size_t count)
{
    const unsigned char *p = s;
    for (size_t i = 0; i < count; ++i) {
        if (p[i] == (unsigned char)c) { return (void *)(p + i); }
    }
    return NULL;
}
size_t strlen(const char *s)
{
    size_t n = 0;
    while (s[n]) { ++n; }
    return n;
}
size_t strnlen(const char *s, size_t limit)
{
    size_t n = 0;
    while (n < limit && s[n]) { ++n; }
    return n;
}
int strcmp(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return (unsigned char)*a<(unsigned char)*b ? -1 : (unsigned char)*a>(unsigned char) * b;
}
int strncmp(const char *a, const char *b, size_t count)
{
    for (; count; --count, ++a, ++b) {
        if (*a != *b) { return (unsigned char)*a < (unsigned char)*b ? -1 : 1; }
        if (!*a) { return 0; }
    }
    return 0;
}
char *strcpy(char *destination, const char *source)
{
    char *d = destination;
    while ((*d++ = *source++)) {}
    return destination;
}
size_t strlcpy(char *destination, const char *source, size_t capacity)
{
    size_t length = strlen(source);
    if (capacity) {
        size_t n = length < capacity - 1 ? length : capacity - 1;
        memcpy(destination, source, n);
        destination[n] = 0;
    }
    return length;
}
char *strncpy(char *destination, const char *source, size_t count)
{
    size_t i = 0;
    for (; i < count && source[i]; ++i) { destination[i] = source[i]; }
    for (; i < count; ++i) { destination[i] = 0; }
    return destination;
}
char *strcat(char *destination, const char *source)
{
    strcpy(destination + strlen(destination), source);
    return destination;
}
char *strchr(const char *s, int c)
{
    for (;; ++s) {
        if (*s == (char)c) { return (char *)s; }
        if (!*s) { return NULL; }
    }
}
char *strrchr(const char *s, int c)
{
    const char *last = NULL;
    for (;; ++s) {
        if (*s == (char)c) { last = s; }
        if (!*s) { return (char *)last; }
    }
}
char *strstr(const char *haystack, const char *needle)
{
    size_t n = strlen(needle);
    if (!n) { return (char *)haystack; }
    for (; *haystack; ++haystack) {
        if (*haystack == *needle && !strncmp(haystack, needle, n)) { return (char *)haystack; }
    }
    return NULL;
}
size_t strspn(const char *s, const char *accept)
{
    size_t n = 0;
    while (s[n] && strchr(accept, s[n])) { ++n; }
    return n;
}
size_t strcspn(const char *s, const char *reject)
{
    size_t n = 0;
    while (s[n] && !strchr(reject, s[n])) { ++n; }
    return n;
}
char *strdup(const char *s)
{
    size_t n = strlen(s) + 1;
    char *p = malloc(n);
    if (p) { memcpy(p, s, n); }
    return p;
}

/* ---- ctype.h (ASCII) ---- */
int isdigit(int c) { return c >= '0' && c <= '9'; }
int isxdigit(int c) { return isdigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }
int isupper(int c) { return c >= 'A' && c <= 'Z'; }
int islower(int c) { return c >= 'a' && c <= 'z'; }
int isalpha(int c) { return isupper(c) || islower(c); }
int isalnum(int c) { return isalpha(c) || isdigit(c); }
int isspace(int c) { return c == ' ' || (c >= '\t' && c <= '\r'); }
int isprint(int c) { return c >= 32 && c < 127; }
int ispunct(int c) { return isprint(c) && c != ' ' && !isalnum(c); }
int toupper(int c) { return islower(c) ? c - 32 : c; }
int tolower(int c) { return isupper(c) ? c + 32 : c; }

/* ---- stdlib.h ---- */
static struct uos_allocator heap;
static bool heap_ready;
static struct uos_pi_mutex heap_lock, stdio_lock;

static struct uos_pi_mutex *lock_runtime(struct uos_pi_mutex *mutex)
{
    int64_t result;
    do {
        result = uos_pi_mutex_lock(mutex, UOS_WAIT_MAX_MS);
    } while (result == UOS_ETIMEDOUT);
    if (result == UOS_EOWNERDEAD) {
        /* A departed allocator or stdio owner may have left partial state. */
        __atomic_store_n(&mutex->word, 1, __ATOMIC_RELEASE);
        result = 0;
    }
    if (result) { return NULL; }
    if (!__atomic_load_n(&mutex->word, __ATOMIC_ACQUIRE)) { return mutex; }
    (void)uos_pi_mutex_unlock(mutex);
    return NULL;
}
static void unlock_runtime(struct uos_pi_mutex **mutex)
{
    if (*mutex) { (void)uos_pi_mutex_unlock(*mutex); }
}
#define LOCK_RUNTIME(name, lock) \
    struct uos_pi_mutex *name __attribute__((cleanup(unlock_runtime))) = lock_runtime(&(lock))
static bool heap_start(void)
{
    if (!heap_ready) { heap_ready = uos_allocator_init(&heap); }
    return heap_ready;
}
enum { TRACE_GUARD = 16, TRACE_FRAMES = 3, TRACE_FREED = 32 };
struct traced_block {
    void *pointer;
    size_t bytes;
    uintptr_t pc[TRACE_FRAMES];
};
struct heap_trace {
    struct traced_block live[UOS_ALLOC_BLOCKS];
    uintptr_t freed[TRACE_FREED];
    unsigned cursor, invalid, bounds;
};
_Static_assert(sizeof(struct heap_trace) <= 4096, "heap trace fits one page");
static struct heap_trace *trace;
static bool trace_checked, trace_reported;

static void trace_init(void)
{
    if (trace_checked) { return; }
    trace_checked = true;
    char value[4];
    if (uos_getenv("UOS_MALLOC_TRACE", value, sizeof(value)) != 1 || value[0] != '1') { return; }
    int64_t base = uos_mmap(NULL, 4096, UOS_READ | UOS_WRITE, UOS_MAP_PRIVATE | UOS_MAP_ANON, 0, 0);
    if (base < 0) {
        (void)uos_puts("malloc trace: metadata unavailable\n");
    } else {
        trace = (void *)(uintptr_t)base;
    }
}

static struct traced_block *trace_find(const void *pointer)
{
    for (unsigned i = 0; i < UOS_ALLOC_BLOCKS; ++i) {
        if (trace->live[i].pointer == pointer) { return &trace->live[i]; }
    }
    return NULL;
}

static void trace_bounds(const struct traced_block *block)
{
    const unsigned char *raw = (const unsigned char *)block->pointer - TRACE_GUARD;
    for (unsigned i = 0; i < TRACE_GUARD; ++i) {
        if (raw[i] != 0xa7 || raw[TRACE_GUARD + block->bytes + i] != 0x7a) {
            ++trace->bounds;
            printf("malloc trace: bounds error ptr=%p bytes=%llu\n", block->pointer, (unsigned long long)block->bytes);
            return;
        }
    }
}

static void trace_invalid(const void *pointer)
{
    bool repeated = false;
    for (unsigned i = 0; i < TRACE_FREED; ++i) { repeated |= trace->freed[i] == (uintptr_t)pointer; }
    ++trace->invalid;
    printf("malloc trace: %s ptr=%p\n", repeated ? "double free" : "invalid pointer", pointer);
}

static void trace_stack(struct traced_block *block, const uintptr_t *frame, uintptr_t pc)
{
    block->pc[0] = pc;
    uintptr_t end = ((uintptr_t)frame & ~4095ULL) + 4096;
    for (unsigned i = 1; i < TRACE_FRAMES; ++i) {
        uintptr_t next = frame[0];
        if ((next & 15) || next <= (uintptr_t)frame || next > end - 2 * sizeof(uintptr_t)) { break; }
        frame = (const uintptr_t *)next;
        block->pc[i] = frame[1];
    }
}

static void trace_guards(unsigned char *raw, size_t bytes)
{
    memset(raw, 0xa7, TRACE_GUARD);
    memset(raw + TRACE_GUARD + bytes, 0x7a, TRACE_GUARD);
}

static void *allocate(size_t bytes, const uintptr_t *frame, uintptr_t pc)
{
    if (!heap_start()) { return NULL; }
    trace_init();
    if (!trace) { return uos_malloc(&heap, bytes); }
    if (!bytes || bytes > UOS_ALLOC_MAX - 2 * TRACE_GUARD) { return NULL; }
    struct traced_block *block = trace_find(NULL);
    if (!block) { return NULL; }
    unsigned char *raw = uos_malloc(&heap, bytes + 2 * TRACE_GUARD);
    if (!raw) { return NULL; }
    trace_guards(raw, bytes);
    *block = (struct traced_block){.pointer = raw + TRACE_GUARD, .bytes = bytes};
    trace_stack(block, frame, pc);
    return block->pointer;
}

void *malloc(size_t bytes)
{
    LOCK_RUNTIME(lock, heap_lock);
    return lock ? allocate(bytes, __builtin_frame_address(0), (uintptr_t)__builtin_return_address(0)) : NULL;
}

void *calloc(size_t count, size_t bytes)
{
    if (count && bytes > SIZE_MAX / count) { return NULL; }
    LOCK_RUNTIME(lock, heap_lock);
    return lock ? allocate(count * bytes, __builtin_frame_address(0), (uintptr_t)__builtin_return_address(0)) : NULL;
}

static void free_unlocked(void *pointer)
{
    if (!pointer || !heap_ready) { return; }
    if (!trace) {
        (void)uos_free(&heap, pointer);
        return;
    }
    struct traced_block *block = trace_find(pointer);
    if (!block) {
        trace_invalid(pointer);
        return;
    }
    trace_bounds(block);
    if (uos_free(&heap, (unsigned char *)pointer - TRACE_GUARD)) {
        trace->freed[trace->cursor++ % TRACE_FREED] = (uintptr_t)pointer;
        *block = (struct traced_block){0};
    }
}

void free(void *pointer)
{
    if (!pointer) { return; }
    LOCK_RUNTIME(lock, heap_lock);
    if (lock) { free_unlocked(pointer); }
}

void *realloc(void *pointer, size_t bytes)
{
    LOCK_RUNTIME(lock, heap_lock);
    if (!lock) { return NULL; }
    const uintptr_t *frame = __builtin_frame_address(0);
    uintptr_t pc = (uintptr_t)__builtin_return_address(0);
    if (!pointer) { return allocate(bytes, frame, pc); }
    if (!heap_start()) { return NULL; }
    if (!trace) { return uos_realloc(&heap, pointer, bytes); }
    struct traced_block *block = trace_find(pointer);
    if (!block) {
        trace_invalid(pointer);
        return NULL;
    }
    if (!bytes) {
        free_unlocked(pointer);
        return NULL;
    }
    if (bytes > UOS_ALLOC_MAX - 2 * TRACE_GUARD) { return NULL; }
    trace_bounds(block);
    unsigned char *raw = uos_realloc(&heap, (unsigned char *)pointer - TRACE_GUARD, bytes + 2 * TRACE_GUARD);
    if (!raw) { return NULL; }
    if (bytes > block->bytes) { memset(raw + TRACE_GUARD + block->bytes, 0, bytes - block->bytes); }
    trace_guards(raw, bytes);
    if (raw + TRACE_GUARD != pointer) { trace->freed[trace->cursor++ % TRACE_FREED] = (uintptr_t)pointer; }
    *block = (struct traced_block){.pointer = raw + TRACE_GUARD, .bytes = bytes};
    trace_stack(block, frame, pc);
    return block->pointer;
}

void uos_malloc_report(void)
{
    LOCK_RUNTIME(lock, heap_lock);
    if (!lock) { return; }
    if (!trace || trace_reported) { return; }
    trace_reported = true;
    unsigned count = 0;
    size_t bytes = 0;
    for (unsigned i = 0; i < UOS_ALLOC_BLOCKS; ++i) {
        const struct traced_block *block = &trace->live[i];
        if (!block->pointer) { continue; }
        trace_bounds(block);
        ++count;
        bytes += block->bytes;
        printf(
            "malloc trace: leak ptr=%p bytes=%llu stack=0x%llx 0x%llx 0x%llx\n", block->pointer,
            (unsigned long long)block->bytes, (unsigned long long)block->pc[0], (unsigned long long)block->pc[1],
            (unsigned long long)block->pc[2]);
    }
    printf(
        "malloc trace: leaks=%u bytes=%llu invalid=%u bounds=%u\n", count, (unsigned long long)bytes, trace->invalid,
        trace->bounds);
}

static int digit_value(int c)
{
    if (isdigit(c)) { return c - '0'; }
    if (islower(c)) { return c - 'a' + 10; }
    if (isupper(c)) { return c - 'A' + 10; }
    return 99;
}
/* Shared parser: optional space, sign and base prefix; saturates on overflow. */
static unsigned long long parse(const char *s, char **end, int base, bool *negative, bool *overflow)
{
    const char *p = s;
    unsigned long long value = 0;
    bool any = false;
    *negative = false;
    *overflow = false;
    while (isspace((unsigned char)*p)) { ++p; }
    if (*p == '+' || *p == '-') {
        *negative = *p == '-';
        ++p;
    }
    if ((base == 0 || base == 16) && p[0] == '0' && (p[1] == 'x' || p[1] == 'X') &&
        digit_value((unsigned char)p[2]) < 16) {
        p += 2;
        base = 16;
    } else if (base == 0 && p[0] == '0') {
        base = 8;
    } else if (base == 0) {
        base = 10;
    }
    if (base < 2 || base > 36) {
        if (end) { *end = (char *)s; }
        return 0;
    }
    for (;; ++p) {
        int d = digit_value((unsigned char)*p);
        if (d >= base) { break; }
        any = true;
        if (value > (~0ULL - (unsigned)d) / (unsigned)base) {
            *overflow = true;
        } else {
            value = value * (unsigned)base + (unsigned)d;
        }
    }
    if (end) { *end = (char *)(any ? p : s); }
    return *overflow ? ~0ULL : value;
}
long long strtoll(const char *s, char **end, int base)
{
    bool negative, overflow;
    unsigned long long v = parse(s, end, base, &negative, &overflow);
    if (negative) { return overflow || v >= (1ULL << 63) ? INT64_MIN : -(long long)v; }
    return overflow || v > (unsigned long long)INT64_MAX ? INT64_MAX : (long long)v;
}
unsigned long long strtoull(const char *s, char **end, int base)
{
    bool negative, overflow;
    unsigned long long v = parse(s, end, base, &negative, &overflow);
    return overflow ? ~0ULL : negative ? 0ULL - v : v;
}
long strtol(const char *s, char **end, int base) { return (long)strtoll(s, end, base); }
unsigned long strtoul(const char *s, char **end, int base) { return (unsigned long)strtoull(s, end, base); }
int atoi(const char *s) { return (int)strtol(s, NULL, 10); }
long atol(const char *s) { return strtol(s, NULL, 10); }
int abs(int n) { return n < 0 ? -n : n; }
long labs(long n) { return n < 0 ? -n : n; }

static void swap_bytes(unsigned char *a, unsigned char *b, size_t size)
{
    while (size--) {
        unsigned char t = *a;
        *a++ = *b;
        *b++ = t;
    }
}
static void
sift(unsigned char *base, size_t root, size_t count, size_t size, int (*compare)(const void *, const void *))
{
    for (;;) {
        size_t child = root * 2 + 1;
        if (child >= count) { return; }
        if (child + 1 < count && compare(base + child * size, base + (child + 1) * size) < 0) { ++child; }
        if (compare(base + root * size, base + child * size) >= 0) { return; }
        swap_bytes(base + root * size, base + child * size, size);
        root = child;
    }
}
/* Heapsort: O(n log n) time, no recursion and no extra memory. */
void qsort(void *base, size_t count, size_t size, int (*compare)(const void *, const void *))
{
    unsigned char *b = base;
    if (count < 2 || !size) { return; }
    for (size_t i = count / 2; i-- > 0;) { sift(b, i, count, size, compare); }
    for (size_t end = count - 1; end > 0; --end) {
        swap_bytes(b, b + end * size, size);
        sift(b, 0, end, size, compare);
    }
}
void *bsearch(const void *key, const void *base, size_t count, size_t size, int (*compare)(const void *, const void *))
{
    const unsigned char *b = base;
    size_t low = 0, high = count;
    while (low < high) {
        size_t mid = low + (high - low) / 2;
        int r = compare(key, b + mid * size);
        if (!r) { return (void *)(b + mid * size); }
        if (r < 0) {
            high = mid;
        } else {
            low = mid + 1;
        }
    }
    return NULL;
}
static char environment_value[APP_ENV_VALUE_BYTES];
char *getenv(const char *name)
{ return uos_getenv(name, environment_value, sizeof(environment_value)) < 0 ? NULL : environment_value; }
void exit(int code)
{
    if (fflush(NULL) && !code) { code = 1; }
    uos_malloc_report();
    (void)uos_call2(UOS_SYS_EXIT, (uint64_t)(unsigned)code, 0);
    for (;;) {}
}

/* ---- stdio.h ---- */
struct sink {
    char *buffer;
    size_t capacity, length;
};
static void emit(struct sink *s, char c)
{
    if (s->length + 1 < s->capacity) { s->buffer[s->length] = c; }
    ++s->length;
}
static void emit_repeat(struct sink *s, char c, int n)
{
    while (n-- > 0) { emit(s, c); }
}
enum { LEFT = 1, PLUS = 2, SPACE = 4, ZERO = 8, ALT = 16 };
/* Lay out sign/prefix, zero or space padding and digits for one field. */
static void
field(struct sink *s, const char *prefix, const char *digits, int count, int width, int precision, unsigned flags)
{
    int plen = (int)strlen(prefix), zeros = precision > count ? precision - count : 0;
    int body = plen + zeros + count, pad = width > body ? width - body : 0;
    if (!(flags & LEFT) && !((flags & ZERO) && precision < 0)) {
        emit_repeat(s, ' ', pad);
        pad = 0;
    }
    for (int i = 0; i < plen; ++i) { emit(s, prefix[i]); }
    if (!(flags & LEFT)) {
        emit_repeat(s, '0', pad);
        pad = 0;
    }
    emit_repeat(s, '0', zeros);
    for (int i = 0; i < count; ++i) { emit(s, digits[i]); }
    emit_repeat(s, ' ', pad);
}
static int to_digits(unsigned long long v, unsigned base, bool upper, char out[24])
{
    const char *set = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    char reversed[24];
    int n = 0;
    do {
        reversed[n++] = set[v % base];
        v /= base;
    } while (v);
    for (int i = 0; i < n; ++i) { out[i] = reversed[n - 1 - i]; }
    return n;
}
static const double powers[] = {1,   1e1,  1e2,  1e3,  1e4,  1e5,  1e6,  1e7,  1e8,
                                1e9, 1e10, 1e11, 1e12, 1e13, 1e14, 1e15, 1e16, 1e17};
/* Fixed or exponent notation; precision is clamped to 17 digits. */
static void format_double(struct sink *s, double v, int width, int precision, unsigned flags, char kind)
{
    char prefix[2] = {0, 0}, digits[64];
    int n = 0;
    bool upper = kind == 'F' || kind == 'E';
    if (precision < 0) { precision = 6; }
    if (precision > 17) { precision = 17; }
    if (v < 0 || (v == 0 && 1 / v < 0)) {
        prefix[0] = '-';
        v = -v;
    } else if (flags & PLUS) {
        prefix[0] = '+';
    } else if (flags & SPACE) {
        prefix[0] = ' ';
    }
    if (v != v || v > 1.7976931348623157e308) {
        const char *word = v != v ? (upper ? "NAN" : "nan") : (upper ? "INF" : "inf");
        field(s, prefix, word, 3, width, -1, flags & ~ZERO);
        return;
    }
    int exponent = 0;
    if (kind == 'e' || kind == 'E') {
        if (v != 0) {
            while (v >= 10) {
                v /= 10;
                ++exponent;
            }
            while (v < 1) {
                v *= 10;
                --exponent;
            }
            /* Rounding can carry into a new leading digit. */
            if (v + 0.5 / powers[precision] >= 10) {
                v /= 10;
                ++exponent;
            }
        }
    } else if (v >= 1e17) {
        format_double(s, prefix[0] == '-' ? -v : v, width, precision, flags, upper ? 'E' : 'e');
        return;
    }
    double rounded = v + 0.5 / powers[precision];
    unsigned long long integer = (unsigned long long)rounded;
    double fraction = rounded - (double)integer;
    unsigned long long scaled = (unsigned long long)(fraction * powers[precision]);
    unsigned long long limit = (unsigned long long)powers[precision];
    if (scaled >= limit) { scaled = limit - 1; }
    n = to_digits(integer, 10, false, digits);
    if (precision || (flags & ALT)) { digits[n++] = '.'; }
    for (int i = precision; i > 0; --i) {
        digits[n + i - 1] = (char)('0' + scaled % 10);
        scaled /= 10;
    }
    n += precision;
    if (kind == 'e' || kind == 'E') {
        digits[n++] = upper ? 'E' : 'e';
        digits[n++] = exponent < 0 ? '-' : '+';
        unsigned e = (unsigned)(exponent < 0 ? -exponent : exponent);
        if (e < 10) { digits[n++] = '0'; }
        char text[24];
        int k = to_digits(e, 10, false, text);
        for (int i = 0; i < k; ++i) { digits[n++] = text[i]; }
    }
    field(s, prefix, digits, n, width, -1, flags);
}
static int format(struct sink *s, const char *f, va_list args)
{
    for (; *f; ++f) {
        if (*f != '%') {
            emit(s, *f);
            continue;
        }
        unsigned flags = 0;
        int width = 0, precision = -1;
        for (;; ++f) {
            char c = f[1];
            if (c == '-') {
                flags |= LEFT;
            } else if (c == '+') {
                flags |= PLUS;
            } else if (c == ' ') {
                flags |= SPACE;
            } else if (c == '0') {
                flags |= ZERO;
            } else if (c == '#') {
                flags |= ALT;
            } else {
                break;
            }
        }
        ++f;
        if (*f == '*') {
            width = va_arg(args, int);
            if (width < 0) {
                flags |= LEFT;
                width = -width;
            }
            ++f;
        } else {
            while (isdigit((unsigned char)*f)) { width = width * 10 + (*f++ - '0'); }
        }
        if (*f == '.') {
            ++f;
            precision = 0;
            if (*f == '*') {
                precision = va_arg(args, int);
                if (precision < 0) { precision = -1; }
                ++f;
            } else {
                while (isdigit((unsigned char)*f)) { precision = precision * 10 + (*f++ - '0'); }
            }
        }
        int length = 0; /* 0 int, 1 long, 2 long long/size, -1 short, -2 char */
        for (;; ++f) {
            if (*f == 'l') {
                ++length;
            } else if (*f == 'h') {
                --length;
            } else if (*f == 'z' || *f == 't' || *f == 'j') {
                length = 2;
            } else {
                break;
            }
        }
        char kind = *f, digits[24], prefix[3] = {0, 0, 0};
        if (!kind) { break; }
        switch (kind) {
            case '%': emit(s, '%'); break;
            case 'c': {
                char c = (char)va_arg(args, int);
                field(s, "", &c, 1, width, -1, flags & ~ZERO);
                break;
            }
            case 's': {
                const char *text = va_arg(args, const char *);
                if (!text) { text = "(null)"; }
                int n = (int)(precision >= 0 ? strnlen(text, (size_t)precision) : strlen(text));
                field(s, "", text, n, width, -1, flags & ~ZERO);
                break;
            }
            case 'd':
            case 'i': {
                long long v = length >= 2 ? va_arg(args, long long)
                    : length == 1         ? va_arg(args, long)
                                          : va_arg(args, int);
                if (length == -1) {
                    v = (short)v;
                } else if (length <= -2) {
                    v = (signed char)v;
                }
                unsigned long long magnitude = v < 0 ? 0ULL - (unsigned long long)v : (unsigned long long)v;
                prefix[0] = v < 0 ? '-' : (flags & PLUS) ? '+' : (flags & SPACE) ? ' ' : 0;
                int n = precision == 0 && !v ? 0 : to_digits(magnitude, 10, false, digits);
                field(s, prefix, digits, n, width, precision, flags);
                break;
            }
            case 'u':
            case 'x':
            case 'X':
            case 'o':
            case 'p': {
                unsigned long long v;
                if (kind == 'p') {
                    v = (uintptr_t)va_arg(args, void *);
                    flags |= ALT;
                } else {
                    v = length >= 2   ? va_arg(args, unsigned long long)
                        : length == 1 ? va_arg(args, unsigned long)
                                      : va_arg(args, unsigned);
                }
                if (kind != 'p' && length == -1) {
                    v = (unsigned short)v;
                } else if (kind != 'p' && length <= -2) {
                    v = (unsigned char)v;
                }
                unsigned base = kind == 'o' ? 8 : kind == 'u' ? 10 : 16;
                if ((flags & ALT) && base == 16 && (v || kind == 'p')) {
                    prefix[0] = '0';
                    prefix[1] = kind == 'X' ? 'X' : 'x';
                }
                int n = precision == 0 && !v ? 0 : to_digits(v, base, kind == 'X', digits);
                if ((flags & ALT) && base == 8 && (!n || digits[0] != '0')) { prefix[0] = '0'; }
                field(s, prefix, digits, n, width, precision, flags);
                break;
            }
            case 'f':
            case 'F':
            case 'e':
            case 'E': format_double(s, va_arg(args, double), width, precision, flags, kind); break;
            default:
                emit(s, '%');
                emit(s, kind);
                break;
        }
    }
    return (int)s->length;
}
int vsnprintf(char *buffer, size_t capacity, const char *format_text, va_list args)
{
    struct sink s = {buffer, capacity, 0};
    int n = format(&s, format_text, args);
    if (capacity) { buffer[s.length < capacity ? s.length : capacity - 1] = 0; }
    return n;
}
int snprintf(char *buffer, size_t capacity, const char *format_text, ...)
{
    va_list args;
    va_start(args, format_text);
    int n = vsnprintf(buffer, capacity, format_text, args);
    va_end(args);
    return n;
}
static int print_unlocked(const char *data, size_t bytes)
{
    for (size_t at = 0; at < bytes;) {
        size_t chunk = bytes - at > 512 ? 512 : bytes - at;
        int64_t written = uos_write(data + at, chunk);
        if (written <= 0 || (uint64_t)written > chunk) { return -1; }
        at += (size_t)written;
    }
    return (int)bytes;
}
static int print_bytes(const char *data, size_t bytes)
{
    LOCK_RUNTIME(lock, stdio_lock);
    return lock ? print_unlocked(data, bytes) : -1;
}
int vprintf(const char *format_text, va_list args)
{
    char text[512];
    va_list copy;
    va_copy(copy, args);
    int n = vsnprintf(text, sizeof(text), format_text, copy);
    va_end(copy);
    if (n < 0) { return n; }
    if ((size_t)n < sizeof(text)) { return print_bytes(text, (size_t)n); }
    /* Longer output: format into a heap buffer when one is available. */
    char *large = malloc((size_t)n + 1);
    if (!large) { return print_bytes(text, sizeof(text) - 1); }
    (void)vsnprintf(large, (size_t)n + 1, format_text, args);
    int written = print_bytes(large, (size_t)n);
    free(large);
    return written;
}
int printf(const char *format_text, ...)
{
    va_list args;
    va_start(args, format_text);
    int n = vprintf(format_text, args);
    va_end(args);
    return n;
}
int puts(const char *s)
{
    LOCK_RUNTIME(lock, stdio_lock);
    return lock && print_unlocked(s, strlen(s)) >= 0 && print_unlocked("\n", 1) == 1 ? 0 : -1;
}
int putchar(int c)
{
    char ch = (char)c;
    return print_bytes(&ch, 1) < 0 ? -1 : (unsigned char)ch;
}

struct uos_file {
    struct uos_file *next;
    unsigned handle;
    unsigned at, end;
    bool readable, writable, output, standard, eof, error;
    unsigned char buffer[512];
};
static FILE regular_input = {.readable = true, .standard = true};
static FILE regular_output = {.handle = 1, .writable = true, .standard = true};
static FILE regular_error = {.handle = 2, .writable = true, .standard = true};
FILE *const stdin = &regular_input, *const stdout = &regular_output, *const stderr = &regular_error;
static FILE *open_streams;
FILE *fopen(const char *path, const char *mode)
{
    if (!path || !mode || !mode[0]) { return NULL; }
    unsigned flags;
    switch (mode[0]) {
        case 'r': flags = UOS_READ; break;
        case 'w': flags = UOS_WRITE | UOS_CREATE | UOS_TRUNC; break;
        case 'a': flags = UOS_WRITE | UOS_CREATE | UOS_APPEND; break;
        default: return NULL;
    }
    bool binary = false, update = false;
    for (const char *s = mode + 1; *s; ++s) {
        if (*s == 'b' && !binary) {
            binary = true;
        } else if (*s == '+' && !update) {
            update = true;
            flags |= UOS_READ | UOS_WRITE;
        } else {
            return NULL;
        }
    }
    FILE *file = calloc(1, sizeof(*file));
    if (!file) { return NULL; }
    int64_t handle = uos_nfd_open(path, flags | UOS_CLOEXEC);
    if (handle < 0) {
        free(file);
        return NULL;
    }
    file->handle = (unsigned)handle;
    file->readable = (flags & UOS_READ) != 0;
    file->writable = (flags & UOS_WRITE) != 0;
    if ((flags & UOS_APPEND) && !update && uos_nfd_seek(file->handle, 0, UOS_SEEK_END) < 0) {
        (void)uos_nfd_close(file->handle);
        free(file);
        return NULL;
    }
    struct uos_pi_mutex *lock = lock_runtime(&stdio_lock);
    if (!lock) {
        (void)uos_nfd_close(file->handle);
        free(file);
        return NULL;
    }
    file->next = open_streams;
    open_streams = file;
    unlock_runtime(&lock);
    return file;
}
static int64_t stream_seek(FILE *file, int64_t offset, unsigned whence)
{ return uos_nfd_seek(file->handle, offset, whence); }
static int flush_unlocked(FILE *file)
{
    if (!file) {
        int result = 0;
        for (FILE *row = open_streams; row; row = row->next) {
            if (row->output && flush_unlocked(row)) { result = EOF; }
        }
        return result;
    }
    if (file->output) {
        while (file->at < file->end) {
            size_t bytes = file->end - file->at;
            int64_t n = uos_nfd_write(file->handle, file->buffer + file->at, bytes);
            if (n <= 0) {
                file->error = true;
                return EOF;
            }
            file->at += (unsigned)n;
        }
    } else if (file->at < file->end && stream_seek(file, -(int64_t)(file->end - file->at), SEEK_CUR) < 0) {
        file->error = true;
        return EOF;
    }
    file->at = file->end = 0;
    return 0;
}
int fflush(FILE *file)
{
    LOCK_RUNTIME(lock, stdio_lock);
    return lock ? flush_unlocked(file) : EOF;
}
int fseek(FILE *file, long offset, int whence)
{
    LOCK_RUNTIME(lock, stdio_lock);
    if (!lock) { return EOF; }
    if (whence < SEEK_SET || whence > SEEK_END) { return EOF; }
    if (file->output && flush_unlocked(file)) { return EOF; }
    if (!file->output && whence == SEEK_CUR) {
        unsigned pending = file->end - file->at;
        if (offset < LONG_MIN + (long)pending) { return EOF; }
        offset -= pending;
    }
    if (stream_seek(file, offset, (unsigned)whence) < 0) {
        file->error = true;
        return EOF;
    }
    file->at = file->end = 0;
    file->eof = false;
    return 0;
}
long ftell(FILE *file)
{
    LOCK_RUNTIME(lock, stdio_lock);
    if (!lock) { return -1; }
    int64_t physical = stream_seek(file, 0, SEEK_CUR);
    if (physical < 0) {
        file->error = true;
        return -1;
    }
    long pending = (long)(file->end - file->at);
    return (long)physical + (file->output ? pending : -pending);
}
int fclose(FILE *file)
{
    struct uos_pi_mutex *lock = lock_runtime(&stdio_lock);
    if (!lock) { return EOF; }
    int result = file->output ? flush_unlocked(file) : 0;
    int64_t close = uos_nfd_close(file->handle);
    if (!file->standard) {
        FILE **link = &open_streams;
        while (*link != file) { link = &(*link)->next; }
        *link = file->next;
    }
    unlock_runtime(&lock);
    if (!file->standard) { free(file); }
    return result || close ? EOF : 0;
}
static bool stream_ready(FILE *file)
{
    if (!file->readable) {
        file->error = true;
        return false;
    }
    if (file->output && flush_unlocked(file)) { return false; }
    file->output = false;
    if (file->at < file->end) { return true; }
    if (file->eof) { return false; }
    int64_t n = uos_nfd_read(file->handle, file->buffer, sizeof(file->buffer));
    if (n < 0) {
        file->error = true;
        return false;
    }
    if (!n) {
        file->eof = true;
        return false;
    }
    file->at = 0;
    file->end = (unsigned)n;
    return true;
}
size_t fread(void *buffer, size_t size, size_t count, FILE *file)
{
    LOCK_RUNTIME(lock, stdio_lock);
    if (!lock) { return 0; }
    if (!size || !count) { return 0; }
    if (count > SIZE_MAX / size) {
        file->error = true;
        return 0;
    }
    size_t wanted = size * count, done = 0;
    while (done < wanted && stream_ready(file)) {
        size_t n = file->end - file->at;
        if (n > wanted - done) { n = wanted - done; }
        memcpy((unsigned char *)buffer + done, file->buffer + file->at, n);
        done += n;
        file->at += (unsigned)n;
    }
    return done / size;
}
size_t fwrite(const void *buffer, size_t size, size_t count, FILE *file)
{
    LOCK_RUNTIME(lock, stdio_lock);
    if (!lock) { return 0; }
    if (!size || !count) { return 0; }
    if (!file->writable || count > SIZE_MAX / size) {
        file->error = true;
        return 0;
    }
    if (!file->standard && !file->output && flush_unlocked(file)) { return 0; }
    file->output = !file->standard;
    size_t wanted = size * count, done = 0;
    while (done < wanted) {
        size_t n = wanted - done;
        if (file->standard) {
            if (n > sizeof(file->buffer)) { n = sizeof(file->buffer); }
            int64_t written = uos_nfd_write(file->handle, (const unsigned char *)buffer + done, n);
            if (written <= 0) {
                file->error = true;
                break;
            }
            done += (size_t)written;
        } else {
            size_t room = sizeof(file->buffer) - file->end;
            if (n > room) { n = room; }
            memcpy(file->buffer + file->end, (const unsigned char *)buffer + done, n);
            file->end += (unsigned)n;
            done += n;
            if (file->end == sizeof(file->buffer) && flush_unlocked(file)) { break; }
        }
    }
    return done / size;
}
int vfprintf(FILE *file, const char *format_text, va_list args)
{
    char local[256];
    va_list copy;
    va_copy(copy, args);
    int size = vsnprintf(local, sizeof(local), format_text, copy);
    va_end(copy);
    if (size < 0) { return EOF; }
    char *text = local;
    if ((unsigned)size >= sizeof(local)) {
        text = malloc((size_t)size + 1);
        if (!text) { return EOF; }
        (void)vsnprintf(text, (size_t)size + 1, format_text, args);
    }
    size_t done = fwrite(text, 1, (size_t)size, file);
    if (text != local) { free(text); }
    return done == (size_t)size ? size : EOF;
}
int fprintf(FILE *file, const char *format_text, ...)
{
    va_list args;
    va_start(args, format_text);
    int n = vfprintf(file, format_text, args);
    va_end(args);
    return n;
}
char *fgets(char *buffer, int capacity, FILE *file)
{
    LOCK_RUNTIME(lock, stdio_lock);
    if (!lock) { return NULL; }
    if (capacity <= 0) { return NULL; }
    int n = 0;
    while (n < capacity - 1 && stream_ready(file)) {
        char ch = (char)file->buffer[file->at++];
        buffer[n++] = ch;
        if (ch == '\n') { break; }
    }
    if (!n && capacity > 1) { return NULL; }
    buffer[n] = 0;
    return buffer;
}
int fputs(const char *text, FILE *file)
{
    size_t bytes = strlen(text);
    return fwrite(text, 1, bytes, file) == bytes ? 0 : -1;
}
int feof(FILE *file)
{
    LOCK_RUNTIME(lock, stdio_lock);
    return lock && file->eof;
}
int ferror(FILE *file)
{
    LOCK_RUNTIME(lock, stdio_lock);
    return !lock || file->error;
}
void clearerr(FILE *file)
{
    LOCK_RUNTIME(lock, stdio_lock);
    if (lock) { file->error = file->eof = false; }
}
