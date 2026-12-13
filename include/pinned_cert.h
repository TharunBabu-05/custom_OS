#ifndef OS_PINNED_CERT_H
#define OS_PINNED_CERT_H
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "rsa_verify.h"

enum { PINNED_CERT_MAX=2048 };
enum cert_result { CERT_OK,CERT_FORMAT,CERT_NAME,CERT_SIGNATURE };
struct pinned_cert {
    unsigned char digest[32],key[64];
    uint64_t not_before,not_after;
    /* A chain-validated RSA key references the caller's leaf DER. */
    struct rsa_public rsa;
};
enum { TLS13_CERT_CHAIN_MAX=4 };
struct tls13_certificate { const void *der;size_t bytes; };
enum cert_result x509_verify_chain(const struct tls13_certificate *,size_t,
    const struct tls13_certificate *,size_t,const char *,uint64_t,struct pinned_cert *);
/* Exact self-signed P-256/SHA-256 leaf for a DNS name. Check its pin and
 * validity with the trust policy before using the returned public key. */
enum cert_result pinned_cert_verify(const void *,size_t,const char *,struct pinned_cert *);
#endif
