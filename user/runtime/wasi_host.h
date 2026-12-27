#ifndef OUROS_WASI_HOST_H
#define OUROS_WASI_HOST_H
/* WASI preview 1 for uwasm (task 608): arguments, environment, clocks,
 * random bytes, sleeping through poll_oneoff, and files and directories
 * confined to the directories preopened with --dir GUEST:HOST. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { WASI_MAX_ARGS = 16, WASI_MAX_ENV = 16, WASI_MAX_PREOPENS = 4, WASI_PATH = 160 };

struct wasi_options {
    unsigned argc, envc, preopens;
    const char *argv[WASI_MAX_ARGS], *env[WASI_MAX_ENV];
    const char *guest[WASI_MAX_PREOPENS], *host[WASI_MAX_PREOPENS];
};
/* Copies the strings it needs; false when a preopen is not a directory. */
bool wasi_setup(const struct wasi_options *);
/* An import by name: its id (from 1) and its signature, one letter per
 * parameter (i for i32, I for i64); every import but proc_exit returns i32. */
unsigned wasi_import(const unsigned char *name, size_t length, const char **parameters, bool *result);
/* Run import id over linear memory [memory, memory + bytes). */
bool wasi_call(
    unsigned id, const uint64_t *args, uint64_t *out, uint8_t *memory, uint64_t bytes, bool *exited,
    unsigned *exit_code);
void wasi_close_all(void);
#endif
