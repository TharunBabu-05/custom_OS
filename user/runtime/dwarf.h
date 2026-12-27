#ifndef OUROS_DWARF_H
#define OUROS_DWARF_H
/* DWARF 4 and 5 for source-level debugging of AArch64 ELF64 programs (task
 * 605): line tables (version 2 to 5), call-frame information from
 * .debug_frame, and functions, parameters, local variables and their types
 * from .debug_info. Everything reads from one in-memory ELF image and checks
 * every bound; nothing allocates. 32-bit DWARF only; split DWARF (strx,
 * addrx) and .eh_frame are not read. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct dwarf_section {
    const unsigned char *data;
    size_t size;
    uint64_t address;
};
struct dwarf {
    struct dwarf_section elf, info, abbrev, line, str, line_str, frame, symtab, strtab;
};
bool dwarf_open(struct dwarf *, const void *elf, size_t bytes);

/* The line-table row covering pc: its source file (the name as recorded,
 * with its directory when the table gives one), line, and the addresses
 * [start, end) the row covers. */
struct dwarf_line {
    char file[96];
    unsigned line;
    uint64_t start, end;
};
bool dwarf_line_at(const struct dwarf *, uint64_t pc, struct dwarf_line *);
/* The lowest statement address of `line` in a file whose name ends with
 * `file` at a path boundary; a line with no code moves to the next one that
 * has code. 0 when none. *actual gets the line chosen. */
uint64_t dwarf_line_address(const struct dwarf *, const char *file, unsigned line, unsigned *actual);

/* Call-frame rules at pc. Registers 0 to 30 are x0 to x30, 31 is sp. */
enum dwarf_rule_kind { DWARF_SAME, DWARF_UNDEFINED, DWARF_OFFSET, DWARF_REGISTER };
struct dwarf_rule {
    enum dwarf_rule_kind kind;
    int64_t value; /* DWARF_OFFSET: from the CFA; DWARF_REGISTER: the register */
};
struct dwarf_frame {
    unsigned cfa_register;
    int64_t cfa_offset;
    struct dwarf_rule rules[32];
};
bool dwarf_frame_at(const struct dwarf *, uint64_t pc, struct dwarf_frame *);

/* The function containing pc and its parameters and variables (those in
 * lexical blocks only when the block contains pc). A variable's address is
 * the frame base plus `offset` (DW_OP_fbreg); the frame base is the CFA
 * (DW_OP_call_frame_cfa) or a register plus an offset (DW_OP_bregN). */
enum { DWARF_VARIABLES = 24 };
struct dwarf_variable {
    const char *name;
    int64_t offset;
    bool located, parameter;
    uint64_t type; /* .debug_info offset of its type, 0 for none */
};
struct dwarf_function {
    const char *name;
    uint64_t low, high;
    bool cfa_base;
    unsigned base_register;
    int64_t base_offset;
    unsigned count;
    struct dwarf_variable variables[DWARF_VARIABLES];
};
bool dwarf_function_at(const struct dwarf *, uint64_t pc, struct dwarf_function *);
/* The first statement after a function's prologue: the first line-table row
 * past `low` with a different line. */
uint64_t dwarf_after_prologue(const struct dwarf *, uint64_t low);

/* A type, with typedefs and qualifiers followed. kind: 'i' signed, 'u'
 * unsigned, 'c' character, 'b' boolean, 'f' floating, 'p' pointer, 's'
 * structure or union, 'a' array, 'e' enumeration, '?' anything else. */
struct dwarf_type {
    char kind;
    unsigned size;
    const char *name;
    uint64_t offset; /* the resolved DIE */
};
bool dwarf_type(const struct dwarf *, uint64_t offset, struct dwarf_type *);
/* A structure's members, in order. */
struct dwarf_member {
    const char *name;
    uint64_t offset, type;
};
unsigned dwarf_members(const struct dwarf *, uint64_t structure, struct dwarf_member *, unsigned capacity);

/* An ELF symbol's address by name (from .symtab), 0 when absent. */
uint64_t dwarf_symbol(const struct dwarf *, const char *name, uint64_t *size);
#endif
