/* x509_verify_path for scripts/x509-path-cases.py (task 590):
 *   x509-path ANCHORS HOST|- server|client UNIX-SECONDS CRLS CERT...
 * ANCHORS and CRLS are comma-separated DER files, or - for none. The chain
 * is leaf first. Prints the result name. */
#include "pinned_cert.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { FILES = 8, BYTES = 4096 };
static unsigned char storage[3 * FILES][BYTES];
static unsigned used;

static bool load(const char *path, struct tls13_certificate *out)
{
    FILE *file = used < 3 * FILES ? fopen(path, "rb") : NULL;
    if (!file) { return false; }
    size_t bytes = fread(storage[used], 1, BYTES, file);
    bool whole = feof(file) && bytes;
    fclose(file);
    *out = (struct tls13_certificate){storage[used++], bytes};
    return whole;
}

static size_t load_list(char *list, struct tls13_certificate *out)
{
    size_t count = 0;
    if (!strcmp(list, "-")) { return 0; }
    for (char *item = strtok(list, ","); item; item = strtok(NULL, ",")) {
        if (count == FILES || !load(item, &out[count])) {
            printf("cannot read %s\n", item);
            exit(2);
        }
        ++count;
    }
    return count;
}

int main(int argc, char **argv)
{
    static const char *const names[] = {"OK", "FORMAT", "NAME", "SIGNATURE", "EXPIRED", "CONSTRAINT", "REVOKED"};
    if (argc < 7 || argc - 6 > TLS13_CERT_CHAIN_MAX) {
        puts("Usage: x509-path ANCHORS HOST|- server|client UNIX-SECONDS CRLS CERT...");
        return 2;
    }
    struct tls13_certificate anchors[FILES], crls[FILES], chain[TLS13_CERT_CHAIN_MAX];
    struct x509_trust trust = {.anchors = anchors, .crls = crls};
    trust.count = load_list(argv[1], anchors);
    trust.now = strtoull(argv[4], NULL, 10);
    trust.crl_count = load_list(argv[5], crls);
    size_t count = 0;
    for (int i = 6; i < argc; ++i) {
        if (!load(argv[i], &chain[count++])) {
            printf("cannot read %s\n", argv[i]);
            return 2;
        }
    }
    const char *host = strcmp(argv[2], "-") ? argv[2] : NULL;
    struct pinned_cert leaf;
    enum cert_result result =
        x509_verify_path(chain, count, &trust, host, strcmp(argv[3], "client") ? X509_SERVER : X509_CLIENT, &leaf);
    puts(result < sizeof(names) / sizeof(*names) ? names[result] : "UNKNOWN");
    return 0;
}
