#ifndef OS_NATIVE_DEV_H
#define OS_NATIVE_DEV_H
#include "libc.h"
#include "user.h"

enum { DEV_PATH = 128, DEV_SOURCE_MAX = 32768, NATIVE_HEADER = 256, NATIVE_SECTION_MAX = 32768 };
enum native_section { NATIVE_TEXT, NATIVE_RO, NATIVE_DATA, NATIVE_BSS, NATIVE_SECTIONS };
struct native_image {
    size_t size[NATIVE_SECTIONS];
    unsigned char data[NATIVE_BSS][NATIVE_SECTION_MAX];
};
bool dev_read(const char *path, void *buffer, size_t capacity, size_t *size);
char *dev_source(const char *path, size_t limit, size_t *size);
bool dev_args_add(struct app_args *args, const char *word);
bool dev_data_path(const char *path);
void dev_le(unsigned char *p, uint64_t value, unsigned n);
uint64_t native_address(const struct native_image *image, unsigned section, size_t offset);
bool native_emit(struct native_image *image, unsigned section, const void *data, size_t size);
bool native_elf(const struct native_image *image, size_t entry, const char *path);
bool native_relative(int64_t distance, unsigned bits, unsigned shift, uint32_t *field);
bool native_mov(struct native_image *image, unsigned reg, bool wide, uint64_t value);
bool native_insn(struct native_image *image, uint32_t word);
bool native_debug_map(const struct native_image *, const uint16_t *, const char *);
#endif
