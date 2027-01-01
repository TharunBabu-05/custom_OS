/* look (task 669): the binary search finds exactly what a linear scan finds,
 * for every prefix of every word of a sorted 500-word list. */
#include "look.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char file[16384];
static size_t file_bytes;
static char output[16384];
static size_t used;

static long read_at(void *context, uint64_t offset, char *data, size_t bytes)
{
    (void)context;
    if (offset >= file_bytes) { return 0; }
    size_t n = file_bytes - offset < bytes ? file_bytes - offset : bytes;
    memcpy(data, file + offset, n);
    return (long)n;
}
static bool collect(void *context, const char *data, size_t bytes)
{
    (void)context;
    if (bytes > sizeof(output) - 1 - used) { return false; }
    memcpy(output + used, data, bytes);
    used += bytes;
    output[used] = 0;
    return true;
}
static int by_text(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

int main(void)
{
    static char words[500][12];
    static char *order[500];
    unsigned seed = 669;
    for (int i = 0; i < 500; ++i) {
        int n = 2 + (int)((seed = seed * 1103515245u + 12345u) >> 16) % 8;
        for (int k = 0; k < n; ++k) { words[i][k] = (char)('a' + ((seed = seed * 1103515245u + 12345u) >> 16) % 6); }
        words[i][n] = 0;
        order[i] = words[i];
    }
    qsort(order, 500, sizeof(*order), by_text);
    for (int i = 0; i < 500; ++i) {
        size_t n = strlen(order[i]);
        memcpy(file + file_bytes, order[i], n);
        file[file_bytes + n] = '\n';
        file_bytes += n + 1;
    }
    unsigned failed = 0, keys = 0;
    for (int i = 0; i < 500; ++i) {
        for (size_t length = 1; length <= strlen(order[i]); ++length) {
            char key[12], want[16384];
            memcpy(key, order[i], length);
            key[length] = 0;
            size_t w = 0;
            for (int j = 0; j < 500; ++j) {
                if (!strncmp(order[j], key, length)) { w += (size_t)sprintf(want + w, "%s\n", order[j]); }
            }
            used = 0;
            output[0] = 0;
            int status = lk_look(read_at, file_bytes, key, false, false, collect, NULL);
            ++keys;
            if (status || strcmp(output, want)) {
                if (failed < 5) { printf("FAIL key %s: status %d\n", key, status); }
                ++failed;
            }
        }
    }
    used = 0;
    if (lk_look(read_at, file_bytes, "zz", false, false, collect, NULL) != 1 || used) {
        printf("FAIL absent\n"), ++failed;
    }
    /* fold and dictionary order on a small list sorted that way */
    const char *folded = "Apple\napricot\nBanana\nbanner\nCherry\n";
    file_bytes = strlen(folded);
    memcpy(file, folded, file_bytes);
    used = 0;
    if (lk_look(read_at, file_bytes, "ban", true, false, collect, NULL) || strcmp(output, "Banana\nbanner\n")) {
        printf("FAIL fold: [%s]\n", output);
        ++failed;
    }
    const char *dictionary = "co-op\ncoop\ncorn\n";
    file_bytes = strlen(dictionary);
    memcpy(file, dictionary, file_bytes);
    used = 0;
    if (lk_look(read_at, file_bytes, "coo", false, true, collect, NULL) || strcmp(output, "co-op\ncoop\n")) {
        printf("FAIL dictionary: [%s]\n", output);
        ++failed;
    }
    if (failed) {
        printf("%u of %u keys failed\n", failed, keys + 3);
        return 1;
    }
    printf("PASS: look matched a linear scan for %u keys, plus fold, dictionary and absent cases.\n", keys);
    return 0;
}
