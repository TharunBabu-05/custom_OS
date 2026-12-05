#ifndef OUROS_STORAGE_CRYPT_H
#define OUROS_STORAGE_CRYPT_H
#include "aes.h"
#include "block.h"

enum { STORAGE_CRYPT_HEADER_LBA=1 };
struct storage_crypt {
    struct block_device raw;
    struct aes256_xts keys;
    const struct aes256_xts *kernel_keys;
    uint32_t start,sectors;
};
bool storage_crypt_present(const unsigned char header[512]);
bool storage_crypt_header(unsigned char header[512],const unsigned char salt[16],
                          const void *password,size_t length,uint32_t start,uint32_t sectors,
                          struct aes256_xts *);
bool storage_crypt_unlock(const unsigned char header[512],const void *password,size_t length,
                          uint32_t start,uint32_t sectors,struct aes256_xts *);
struct block_device storage_crypt_device(struct storage_crypt *);
#endif
