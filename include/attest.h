#ifndef OUROS_ATTEST_H
#define OUROS_ATTEST_H
#include <stdbool.h>
#include <stddef.h>
#include "user_security.h"

void attest_boot(uintptr_t dtb, bool enforcing);
void attest_boot_config(void);
void attest_elf(const char *label, const unsigned char digest[32], bool signed_image);
void attest_quote(const unsigned char nonce[32], struct uos_attestation *);
bool attest_event(uint64_t sequence, struct uos_measurement *);
bool exec_signature_required(void);
unsigned exec_key_count(void);
bool attest_command(const char *);
#endif
