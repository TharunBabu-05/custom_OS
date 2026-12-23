
#ifndef OUROS_NATIVE_OBJECT_H
#define OUROS_NATIVE_OBJECT_H
#include "native_dev.h"

enum { OBJ_UNDEF = 0xffff, OBJ_ABS = 0xfffe, OBJ_SYMBOLS = 512, OBJ_RELOCS = 1024, OBJ_NAME = 48, OBJ_MAX = 32768 };
enum {
    OBJ_ABS64 = 257,
    OBJ_PREL32 = 261,
    OBJ_ADR = 274,
    OBJ_ADRP = 275,
    OBJ_ADD_LO12 = 277,
    OBJ_LDST8 = 278,
    OBJ_CONDBR = 280,
    OBJ_JUMP = 282,
    OBJ_CALL = 283,
    OBJ_LDST16 = 284,
    OBJ_LDST32 = 285,
    OBJ_LDST64 = 286,
    OBJ_LDST128 = 299
};
struct obj_symbol {
    char name[OBJ_NAME];
    uint64_t value;
    uint16_t section;
    bool global;
};
struct obj_reloc {
    uint32_t offset;
    uint16_t symbol, type;
    uint8_t section;
    int64_t addend;
};
struct obj_output {
    struct obj_symbol symbol[OBJ_SYMBOLS];
    struct obj_reloc reloc[OBJ_RELOCS];
    unsigned symbols, relocs, align[NATIVE_SECTIONS];
};
bool native_object(const struct native_image *, const struct obj_output *, const char *);
uint64_t obj_get(const unsigned char *, unsigned bytes);
bool obj_patch(unsigned char *, unsigned type, uint64_t symbol, int64_t addend, uint64_t pc);

struct obj_view {
    const unsigned char *data;
    size_t bytes;
    uint64_t shoff;
    unsigned sections, symtab, symbols, strtab;
};
struct obj_section {
    uint64_t offset, size, align, flags;
    uint32_t type, link, info, entsize;
};
bool obj_open(struct obj_view *, const void *, size_t);
struct obj_section obj_section(const struct obj_view *, unsigned);
int obj_kind(struct obj_section);
bool obj_symbol(const struct obj_view *, unsigned, struct obj_symbol *);
bool ar_next(const unsigned char *, size_t, size_t *, char member[17], const unsigned char **, size_t *);
void ar_header(unsigned char *, const char *, size_t);
#endif
