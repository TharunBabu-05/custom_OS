#include "probe_vm.h"

bool probe_decode(const void *image, size_t bytes, struct probe_program *p)
{
    if (!image || !p || !bytes || bytes % 8 || bytes > 8 * PROBE_INSNS) { return false; }
    struct probe_program decoded = {.count = (unsigned)(bytes / 8)};
    const unsigned char *raw = image;
    for (unsigned i = 0; i < decoded.count; ++i, raw += 8) {
        uint32_t imm = (uint32_t)raw[4] | (uint32_t)raw[5] << 8 | (uint32_t)raw[6] << 16 | (uint32_t)raw[7] << 24;
        decoded.code[i] = (struct probe_instruction){raw[0], raw[1], raw[2], raw[3], imm};
    }
    if (!probe_verify(&decoded)) { return false; }
    *p = decoded;
    return true;
}

struct effect {
    unsigned reads, writes;
    bool branch;
};
static bool effect(struct probe_instruction i, unsigned pc, unsigned length, struct effect *e)
{
    if (i.dst >= PROBE_REGS || i.src >= PROBE_REGS) { return false; }
    unsigned dst = 1u << i.dst, src = 1u << i.src;
    *e = (struct effect){0};
    switch (i.op) {
        case PROBE_EXIT: return !i.dst && !i.src && !i.aux && !i.imm;
        case PROBE_IMM: e->writes = dst; return !i.src && !i.aux;
        case PROBE_CONTEXT: e->writes = dst; return !i.src && !i.aux && i.imm < PROBE_FIELDS;
        case PROBE_MOV:
            e->reads = src;
            e->writes = dst;
            return !i.aux && !i.imm;
        case PROBE_ADD:
        case PROBE_AND:
            e->reads = dst | src;
            e->writes = dst;
            return !i.aux && !i.imm;
        case PROBE_EQ:
        case PROBE_NE:
        case PROBE_LT:
        case PROBE_GT:
            e->reads = dst;
            e->writes = dst;
            return !i.src && !i.aux;
        case PROBE_MAP_COUNT: e->reads = src; return !i.dst && !i.aux && !i.imm;
        case PROBE_MAP_SUM:
        case PROBE_MAP_HIST: e->reads = dst | src; return !i.aux && !i.imm;
        case PROBE_SAVE:
            if (i.imm >= PROBE_STACK) { return false; }
            e->reads = src;
            e->writes = 1u << (PROBE_REGS + i.imm);
            return !i.dst && !i.aux;
        case PROBE_LOAD:
            if (i.imm >= PROBE_STACK) { return false; }
            e->reads = 1u << (PROBE_REGS + i.imm);
            e->writes = dst;
            return !i.src && !i.aux;
        case PROBE_JZ:
            e->reads = dst;
            e->branch = true;
            return !i.src && !i.aux && i.imm > pc && i.imm < length;
        case PROBE_LOOP: e->branch = true; return !i.dst && !i.src && i.imm < pc && i.aux && i.aux <= PROBE_LOOP_MAX;
        case PROBE_COUNT: e->reads = src; return !i.dst && !i.aux && i.imm < PROBE_COUNTERS;
        case PROBE_HISTOGRAM: e->reads = src; return !i.dst && i.aux < 64 && !i.imm;
        default: return false;
    }
}

static bool merge(unsigned state[PROBE_INSNS], uint64_t *reached, unsigned pc, unsigned value)
{
    uint64_t bit = UINT64_C(1) << pc;
    bool first = !(*reached & bit);
    unsigned joined = first ? value : state[pc] & value;
    bool changed = first || joined != state[pc];
    state[pc] = joined;
    *reached |= bit;
    return changed;
}

bool probe_verify(const struct probe_program *p)
{
    if (!p || !p->count || p->count > PROBE_INSNS || p->code[p->count - 1].op != PROBE_EXIT) { return false; }
    struct effect effects[PROBE_INSNS];
    unsigned state[PROBE_INSNS] = {0}, loops = 0;
    for (unsigned pc = 0; pc < p->count; ++pc) {
        if (!effect(p->code[pc], pc, p->count, &effects[pc]) || (p->code[pc].op == PROBE_LOOP && ++loops > 1)) {
            return false;
        }
    }
    uint64_t reached = 1;
    bool changed;
    do {
        changed = false;
        for (unsigned pc = 0; pc < p->count; ++pc) {
            if (!(reached & (UINT64_C(1) << pc)) || p->code[pc].op == PROBE_EXIT) { continue; }
            unsigned next = state[pc] | effects[pc].writes;
            changed |= merge(state, &reached, pc + 1, next);
            if (effects[pc].branch) { changed |= merge(state, &reached, p->code[pc].imm, next); }
        }
    } while (changed);
    for (unsigned pc = 0; pc < p->count; ++pc) {
        if (!(reached & (UINT64_C(1) << pc)) || (state[pc] & effects[pc].reads) != effects[pc].reads) { return false; }
    }
    return true;
}

static void add(uint64_t *counter, uint64_t value)
{ *counter = UINT64_MAX - *counter < value ? UINT64_MAX : *counter + value; }

unsigned probe_bucket(uint64_t value)
{
    unsigned bucket = value ? 64u - (unsigned)__builtin_clzll(value) : 0;
    return bucket < PROBE_MAP_BUCKETS ? bucket : PROBE_MAP_BUCKETS - 1;
}

static struct probe_map_entry *map_entry(struct probe_map *map, uint64_t key)
{
    if (!map) { return NULL; }
    unsigned start = (unsigned)((key * 0x9e3779b97f4a7c15ULL) >> 59) % PROBE_MAP_KEYS;
    for (unsigned n = 0; n < PROBE_MAP_KEYS; ++n) {
        struct probe_map_entry *e = &map->entry[(start + n) % PROBE_MAP_KEYS];
        if (e->used && e->key == key) { return e; }
        if (!e->used) {
            *e = (struct probe_map_entry){.key = key, .used = true};
            return e;
        }
    }
    ++map->dropped;
    return NULL;
}

void probe_run(const struct probe_program *p, const struct probe_context *context, uint64_t out[PROBE_COUNTERS])
{ probe_run_map(p, context, out, NULL); }

void probe_run_map(
    const struct probe_program *p, const struct probe_context *context, uint64_t out[PROBE_COUNTERS],
    struct probe_map *map)
{
    uint64_t registers[PROBE_REGS] = {0}, stack[PROBE_STACK] = {0};
    unsigned pc = 0, iterations = 0;
    for (unsigned budget = PROBE_INSNS * (1 + PROBE_LOOP_MAX); budget-- && pc < p->count;) {
        const struct probe_instruction i = p->code[pc++];
        uint64_t *dst = &registers[i.dst], src = registers[i.src];
        switch (i.op) {
            case PROBE_EXIT: return;
            case PROBE_IMM: *dst = i.imm; break;
            case PROBE_CONTEXT: *dst = context->field[i.imm]; break;
            case PROBE_MOV: *dst = src; break;
            case PROBE_ADD: *dst += src; break;
            case PROBE_AND: *dst &= src; break;
            case PROBE_EQ: *dst = *dst == i.imm; break;
            case PROBE_NE: *dst = *dst != i.imm; break;
            case PROBE_LT: *dst = *dst < i.imm; break;
            case PROBE_GT: *dst = *dst > i.imm; break;
            case PROBE_MAP_COUNT: {
                struct probe_map_entry *e = map_entry(map, src);
                if (e) { add(&e->count, 1); }
                break;
            }
            case PROBE_MAP_SUM: {
                struct probe_map_entry *e = map_entry(map, src);
                if (e) {
                    add(&e->count, 1);
                    add(&e->sum, *dst);
                }
                break;
            }
            case PROBE_MAP_HIST: {
                struct probe_map_entry *e = map_entry(map, src);
                if (e) {
                    add(&e->count, 1);
                    add(&e->sum, *dst);
                    add(&e->hist[probe_bucket(*dst)], 1);
                }
                break;
            }
            case PROBE_SAVE: stack[i.imm] = src; break;
            case PROBE_LOAD: *dst = stack[i.imm]; break;
            case PROBE_JZ:
                if (!*dst) { pc = i.imm; }
                break;
            case PROBE_LOOP:
                if (iterations < i.aux) {
                    ++iterations;
                    pc = i.imm;
                }
                break;
            case PROBE_COUNT: add(&out[i.imm], src); break;
            case PROBE_HISTOGRAM: {
                uint64_t bucket = src >> i.aux;
                add(&out[bucket < PROBE_COUNTERS ? bucket : PROBE_COUNTERS - 1], 1);
                break;
            }
            default: return;
        }
    }
}
