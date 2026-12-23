#ifndef OS_X25519_H
#define OS_X25519_H
#include <stdbool.h>

/* Return false for an all-zero shared secret. Inputs may alias output. */
bool x25519(const unsigned char scalar[32], const unsigned char peer[32], unsigned char out[32]);
#endif
