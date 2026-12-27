/* Device attestation (task 595).
 *   attest provision [replace]   create the device key (root)
 *   attest quote NONCE-HEX       print a signed document for the nonce
 * uhttpd serves the same document at /attest/NONCE over TLS. */
#include "attest_doc.h"
#include "libc.h"
#include "native_dev.h"
#include "user.h"

static bool parse_nonce(const char *text, unsigned char nonce[32])
{
    if (strlen(text) != 64) { return false; }
    for (unsigned i = 0; i < 32; ++i) {
        unsigned value = 0;
        for (unsigned j = 0; j < 2; ++j) {
            char c = text[2 * i + j];
            unsigned digit = c >= '0' && c <= '9' ? (unsigned)(c - '0')
                : c >= 'a' && c <= 'f'            ? (unsigned)(c - 'a' + 10)
                                                  : 16;
            if (digit > 15) { return false; }
            value = value * 16 + digit;
        }
        nonce[i] = (unsigned char)value;
    }
    return true;
}

int app_main(void)
{
    char mode[16], value[72];
    unsigned argc = uos_argc();
    if (argc >= 2 && uos_arg(1, mode, sizeof(mode)) > 0) {
        if (!strcmp(mode, "provision") && argc <= 3) {
            bool replace = argc == 3 && uos_arg(2, value, sizeof(value)) > 0 && !strcmp(value, "replace");
            bool restricted;
            const char *failure = attest_provision(replace, &restricted);
            if (failure) {
                uos_puts("attest: ");
                uos_puts(failure);
                uos_puts("\n");
                return 1;
            }
            /* Record the public key from here, out of band, to enroll the
             * device with a verifier (scripts/attest-verify.py --key). */
            unsigned char public_key[64];
            size_t bytes;
            if (!dev_read(ATTEST_PUBLIC_PATH, public_key, sizeof(public_key), &bytes) || bytes != sizeof(public_key)) {
                uos_puts("attest: the device public key is missing\n");
                return 1;
            }
            uos_puts("attest: device key ready in " ATTEST_DIRECTORY "\n");
            if (!restricted) {
                uos_puts("attest: warning: no file modes on this volume; local programs can read the key\n");
            }
            for (unsigned half = 0; half < 2; ++half) {
                char line[96];
                size_t used = (size_t)snprintf(line, sizeof(line), "attest: public %c ", half ? 'y' : 'x');
                for (unsigned i = 0; i < 32; ++i) {
                    used += (size_t)snprintf(line + used, sizeof(line) - used, "%02x", public_key[32 * half + i]);
                }
                memcpy(line + used, "\n", 2);
                uos_puts(line);
            }
            return 0;
        }
        unsigned char nonce[32];
        if (!strcmp(mode, "quote") && argc == 3 && uos_arg(2, value, sizeof(value)) > 0 && parse_nonce(value, nonce)) {
            static char document[24576];
            size_t bytes = attest_document(nonce, document, sizeof(document));
            if (!bytes) {
                uos_puts("attest: no document (provision a device key first)\n");
                return 1;
            }
            uos_puts(document);
            return 0;
        }
    }
    uos_puts("Usage: attest provision [replace] | attest quote NONCE-HEX\n");
    return 2;
}
