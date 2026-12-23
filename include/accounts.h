#ifndef OS_ACCOUNTS_H
#define OS_ACCOUNTS_H
#include "user_abi.h"
#include <stddef.h>
#include <stdbool.h>

bool account_password_hash(const void *, size_t, const unsigned char salt[16], unsigned char hash[32]);
bool accounts_authenticate(const char *, const void *, size_t, struct uos_credentials *);
bool accounts_lookup(const char *, struct uos_credentials *);
bool accounts_home(unsigned uid, unsigned gid, char *path);
bool accounts_command(const char *);
bool accounts_empty(void);
bool accounts_name_valid(const char *);
bool accounts_uid_enabled(unsigned uid);
#endif
