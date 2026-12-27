#ifndef OUROS_ATTEST_DOC_H
#define OUROS_ATTEST_DOC_H
/* Signed attestation documents (task 595). The device key is a P-256 scalar
 * in /data/.attest/device.key (mode 0600 where the volume has file modes,
 * created by attest_provision). The
 * leading dot keeps it out of uhttpd's static files, which refuse dot paths.
 * It is imported into the kernel keyring for each document, so programs sign
 * through UOS_KEY_SIGN and the scalar does not stay in their memory.
 *
 * A document is text:
 *   OurOS attestation v1
 *   nonce HEX            the verifier's 32 bytes
 *   quote HEX            struct uos_attestation for that nonce
 *   event HEX            one struct uos_measurement per line, oldest first
 *   public HEX           the device public key, x then y
 *   signature HEX        ECDSA P-256, DER, over SHA-256 of all lines above
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#define ATTEST_DIRECTORY "/data/.attest"
#define ATTEST_KEY_PATH ATTEST_DIRECTORY "/device.key"
#define ATTEST_PUBLIC_PATH ATTEST_DIRECTORY "/device.pub"
/* Create the device key when there is none (or replace it); 0 when a key
 * exists afterwards, else the reason. *restricted is false when the data
 * volume has no file modes, so the key file could not be made 0600. */
const char *attest_provision(bool replace, bool *restricted);
/* The document for nonce into out; its length, or 0 on failure. */
size_t attest_document(const unsigned char nonce[32], char *out, size_t capacity);
#endif
