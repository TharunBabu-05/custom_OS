#ifndef OS_ELF_APP_H
#define OS_ELF_APP_H
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#if defined(__riscv) && __riscv_xlen == 64
#define APP_VA_BASE 0x40000000ULL
#ifdef OUROS_RV64_SHARED_CORE
/* Slot 3 of Sv39 holds the shared mmap and large ELF arena. */
#define APP_LARGE_BASE 0xc0000000ULL
#else
#define APP_LARGE_BASE APP_VA_BASE
#endif
#elif defined(__x86_64__) && !__STDC_HOSTED__
#define APP_VA_BASE 0x100000000ULL
#define APP_LARGE_BASE APP_VA_BASE
#else
#define APP_VA_BASE 0x2000000000ULL
#define APP_LARGE_BASE 0x2070000000ULL
#endif
enum {
    APP_PAGE_BYTES = 4096,
#ifdef OUROS_RV64_SHARED_CORE
    APP_LEGACY_IMAGE_PAGES = 192, /* Matches user/runtime/user-riscv64.ld. */
#else
    APP_LEGACY_IMAGE_PAGES = 16,
#endif
    APP_STACK_PAGES = 4,
    APP_IMAGE_BYTES = 16 * 1024 * 1024,
    APP_ELF_MAX_BYTES = APP_IMAGE_BYTES,
    APP_ELF_MAX_SEGMENTS = 8
};
enum { APP_PF_X = 1, APP_PF_W = 2, APP_PF_R = 4 };
enum { APP_ELF_SIGNATURE_BYTES = 104 };
bool app_elf_authenticate(const void *, size_t, size_t *, unsigned char digest[32], bool *signed_image);
struct app_segment {
    uint64_t vaddr, offset, filesz, memsz;
    uint32_t flags;
};
struct app_image_plan {
    uint64_t entry, end, bias, dynamic, interpreter;
    unsigned dynamic_bytes, interpreter_bytes;
    struct app_segment segments[APP_ELF_MAX_SEGMENTS];
    unsigned count;
};
enum app_elf_result {
    APP_ELF_OK,
    APP_ELF_ARGUMENT,
    APP_ELF_FORMAT,
    APP_ELF_BOUNDS,
    APP_ELF_SEGMENT,
    APP_ELF_ENTRY,
    APP_ELF_UNSUPPORTED
};
/* Pure bounded parser; no allocation, copies, mappings or code execution.
 * ELF64 little-endian for the build architecture. Program headers describe loading;
 * section/debug metadata is deliberately ignored. Failure preserves *out.
 * Each PT_LOAD starts on a page and owns disjoint whole pages, with R,
 * R|X or R|W permissions. Writable executable pages are never accepted. */
enum app_elf_result app_elf_plan(const void *image, size_t bytes, struct app_image_plan *out);
enum app_elf_result
app_elf_plan_at(const void *image, size_t bytes, uint64_t bias, bool library, struct app_image_plan *out);
bool app_elf_pie(const void *image, size_t bytes);
const unsigned char *
app_elf_file_at(const unsigned char *image, const struct app_image_plan *, uint64_t address, uint64_t bytes);
bool app_elf_writable(const struct app_image_plan *, uint64_t address, uint64_t bytes);
struct app_elf_dynamic {
    uint64_t strings, symbols, hash, rela, rela_bytes, plt, plt_bytes;
    uint32_t string_bytes, needed[4];
    unsigned needed_count;
};
bool app_elf_dynamic(const unsigned char *image, const struct app_image_plan *, struct app_elf_dynamic *);
typedef bool (*app_elf_resolve)(void *, const char *, uint64_t *);
typedef bool (*app_elf_store)(void *, uint64_t, uint64_t);
bool app_elf_relocate(
    const unsigned char *image, const struct app_image_plan *, const struct app_elf_dynamic *, app_elf_resolve,
    app_elf_store, void *);
bool app_elf_symbol(
    const unsigned char *image, const struct app_image_plan *, const struct app_elf_dynamic *, const char *name,
    uint64_t *value);
const char *app_elf_string(
    const unsigned char *image, const struct app_image_plan *, const struct app_elf_dynamic *, uint64_t offset);
bool app_elf_machine(const void *image, size_t bytes, uint16_t *machine_out);
const char *app_elf_error(enum app_elf_result result);
#endif
