#ifndef OUROS_SECURITY_AUDIT_H
#define OUROS_SECURITY_AUDIT_H
#include <stdbool.h>
#include "user_security.h"

void audit_record(unsigned kind, uint64_t pid, uint32_t uid, uint64_t argument);
void audit_service(void);
void audit_status(struct uos_audit_status *);
bool audit_verify(const unsigned char *expected);
bool audit_read(uint64_t sequence, struct uos_audit_record *);
bool audit_flush(void);
bool audit_command(const char *);
#endif
