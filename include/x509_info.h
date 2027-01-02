#ifndef OUROS_X509_INFO_H
#define OUROS_X509_INFO_H
/* X.509 certificate fields for ucert (task 681), printed as the matching
 * lines of OpenSSL 3's "x509 -text -noout": version, serial, signature
 * algorithm, issuer, validity, subject, key type and size, basic
 * constraints and subject alternative names, then the line of
 * "x509 -fingerprint -sha256". Control characters in names are written as
 * \HH (OpenSSL's esc_ctrl) so a certificate cannot drive the terminal. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef bool (*x509_info_write)(void *context, const char *data, size_t bytes);
/* Prints the DER certificate at the start of der; bytes after it are
 * ignored. Nothing is written when the certificate is malformed; false
 * then, or when a write fails. */
bool x509_info_print(const uint8_t *der, size_t bytes, x509_info_write, void *context);
/* Decodes the first PEM "CERTIFICATE" block of text into out; returns the
 * DER length, or 0 when there is none, it is not base64 or it exceeds cap. */
size_t x509_info_pem(const char *text, size_t bytes, uint8_t *out, size_t cap);
#endif
