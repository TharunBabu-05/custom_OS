
#ifndef OUROS_WASM_NUMERIC_H
#define OUROS_WASM_NUMERIC_H

#include <stdbool.h>
#include <stdint.h>

enum { WASM_I32 = 0x7f, WASM_I64 = 0x7e, WASM_F32 = 0x7d, WASM_F64 = 0x7c };
struct wasm_numeric {
    uint8_t input, count, result;
};
struct wasm_numeric wasm_numeric_type(unsigned op);
bool wasm_numeric_exec(unsigned op, uint64_t left, uint64_t right, uint64_t *result);

#endif
