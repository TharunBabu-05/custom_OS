/* Host checks for the DWARF reader (task 605): tests/fixtures/dwarf_sample.c
 * built for AArch64 with -g -O0, then line tables, frame rules, functions,
 * variables and types, and corrupted copies of the file. */
#include "dwarf.h"
#include "host_assert.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char *slurp(const char *path, size_t *size)
{
    FILE *f = fopen(path, "rb");
    assert(f);
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *data = malloc((size_t)n + 1);
    assert(data && fread(data, 1, (size_t)n, f) == (size_t)n);
    fclose(f);
    data[n] = 0;
    *size = (size_t)n;
    return data;
}
static unsigned marker(const char *source, const char *mark)
{
    const char *at = strstr(source, mark);
    assert(at);
    unsigned line = 1;
    for (const char *p = source; p < at; ++p) { line += *p == '\n'; }
    return line;
}
static const struct dwarf_variable *variable(const struct dwarf_function *f, const char *name)
{
    for (unsigned i = 0; i < f->count; ++i) {
        if (!strcmp(f->variables[i].name, name)) { return &f->variables[i]; }
    }
    return NULL;
}

int main(int argc, char **argv)
{
    assert(argc == 3);
    size_t elf_size, source_size;
    char *elf = slurp(argv[1], &elf_size), *source = slurp(argv[2], &source_size);
    struct dwarf d;
    assert(dwarf_open(&d, elf, elf_size) && d.info.data && d.line.data && d.frame.data && d.abbrev.data);
    unsigned result_line = marker(source, "MARK_RESULT"), loop_line = marker(source, "MARK_LOOP"),
             call_line = marker(source, "MARK_CALL"), empty_line = marker(source, "MARK_EMPTY");

    /* Lines and addresses round-trip; a line without code moves forward. */
    unsigned actual;
    uint64_t result_pc = dwarf_line_address(&d, "dwarf_sample.c", result_line, &actual);
    assert(result_pc && actual == result_line);
    struct dwarf_line line;
    assert(dwarf_line_at(&d, result_pc, &line) && line.line == result_line && line.start == result_pc);
    assert(strstr(line.file, "dwarf_sample.c") && line.end > line.start);
    assert(dwarf_line_address(&d, "fixtures/dwarf_sample.c", result_line, NULL) == result_pc);
    assert(!dwarf_line_address(&d, "sample.c", result_line, NULL)); /* not at a path boundary */
    assert(!dwarf_line_address(&d, "other.c", result_line, NULL));
    assert(dwarf_line_address(&d, "dwarf_sample.c", empty_line, &actual) == result_pc && actual == result_line);
    uint64_t loop_pc = dwarf_line_address(&d, "dwarf_sample.c", loop_line, &actual);
    uint64_t call_pc = dwarf_line_address(&d, "dwarf_sample.c", call_line, NULL);
    assert(loop_pc && call_pc && actual == loop_line);
    assert(!dwarf_line_at(&d, 0x10, &line));

    /* Functions, parameters, locals in a lexical block, and types. */
    struct dwarf_function f;
    assert(dwarf_function_at(&d, result_pc, &f) && !strcmp(f.name, "square") && f.cfa_base);
    assert(result_pc >= f.low && result_pc < f.high && dwarf_after_prologue(&d, f.low) == result_pc);
    const struct dwarf_variable *value = variable(&f, "value"), *result = variable(&f, "result");
    assert(value && value->parameter && value->located && result && !result->parameter && result->located);
    struct dwarf_type type;
    assert(dwarf_type(&d, value->type, &type) && type.kind == 'i' && type.size == 4 && !strcmp(type.name, "int"));
    assert(dwarf_function_at(&d, loop_pc, &f) && !strcmp(f.name, "sum_squares"));
    const struct dwarf_variable *where = variable(&f, "where"), *i = variable(&f, "i"), *total = variable(&f, "total");
    assert(where && where->parameter && i && i->located && total);
    assert(dwarf_type(&d, where->type, &type) && type.kind == 'p' && type.size == 8);
    assert(dwarf_type(&d, total->type, &type) && type.kind == 'i' && type.size == 8);
    assert(dwarf_function_at(&d, f.low, &f) && !variable(&f, "i")); /* outside the loop block */
    assert(dwarf_function_at(&d, call_pc, &f) && !strcmp(f.name, "start"));
    const struct dwarf_variable *spot = variable(&f, "spot"), *letter = variable(&f, "letter");
    assert(spot && letter && dwarf_type(&d, letter->type, &type) && type.kind == 'c' && type.size == 1);
    struct dwarf_member members[4];
    assert(dwarf_members(&d, spot->type, members, 4) == 2);
    assert(
        !strcmp(members[0].name, "x") && members[0].offset == 0 && !strcmp(members[1].name, "y") &&
        members[1].offset == 4);
    assert(dwarf_type(&d, spot->type, &type) && type.kind == 's' && type.size == 8 && !strcmp(type.name, "point"));
    assert(!dwarf_function_at(&d, 0x10, &f));

    /* Frame rules: at entry the CFA is sp and x30 holds the return address;
     * in the body x29 and x30 are saved below the CFA. */
    struct dwarf_frame frame;
    assert(dwarf_function_at(&d, loop_pc, &f));
    assert(dwarf_frame_at(&d, f.low, &frame) && frame.cfa_register == 31 && frame.cfa_offset == 0);
    assert(frame.rules[30].kind == DWARF_SAME);
    assert(dwarf_frame_at(&d, loop_pc, &frame) && (frame.cfa_register == 29 || frame.cfa_register == 31));
    assert(frame.cfa_offset > 0 && frame.rules[29].kind == DWARF_OFFSET && frame.rules[30].kind == DWARF_OFFSET);
    assert(frame.rules[29].value < 0 && frame.rules[30].value < 0 && frame.rules[29].value != frame.rules[30].value);
    assert(!dwarf_frame_at(&d, 0x10, &frame));

    uint64_t size = 0;
    assert(
        dwarf_symbol(&d, "counter", &size) && size == 4 && dwarf_symbol(&d, "start", NULL) &&
        !dwarf_symbol(&d, "nope", NULL));
    printf(
        "PASS: DWARF %u line tables, frame rules, functions, parameters, block locals, types and members of "
        "the AArch64 fixture.\n",
        d.line.data[4] | d.line.data[5] << 8);

    /* Corrupted copies: every call returns, and nothing reads out of bounds
     * (checked under the sanitizer builds). */
    char *copy = malloc(elf_size);
    uint32_t seed = 605;
    for (unsigned round = 0; round < 3000; ++round) {
        memcpy(copy, elf, elf_size);
        for (unsigned flips = 1 + round % 8; flips; --flips) {
            seed = seed * 1103515245u + 12345u;
            copy[(seed >> 8) % elf_size] ^= (char)(1u << (seed % 8));
        }
        struct dwarf c;
        if (!dwarf_open(&c, copy, elf_size >> (round % 5 == 4))) { continue; }
        (void)dwarf_line_at(&c, result_pc, &line);
        (void)dwarf_line_address(&c, "dwarf_sample.c", loop_line, NULL);
        (void)dwarf_frame_at(&c, loop_pc, &frame);
        if (dwarf_function_at(&c, loop_pc, &f)) {
            for (unsigned v = 0; v < f.count; ++v) {
                (void)dwarf_type(&c, f.variables[v].type, &type);
                (void)dwarf_members(&c, f.variables[v].type, members, 4);
            }
        }
        (void)dwarf_symbol(&c, "counter", NULL);
    }
    puts("PASS: 3000 corrupted copies of the fixture were read without faults.");
    free(copy);
    free(elf);
    free(source);
    return 0;
}
