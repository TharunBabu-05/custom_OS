#include "native_dev.h"
#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"
#include <reent.h>
#include <time.h>

enum { LUA_ARENA_BYTES = 512 * 1024 };
struct lua_block {
    size_t capacity;
    bool available;
};
struct lua_arena {
    struct lua_block *first;
    unsigned char *end;
};
_Static_assert(sizeof(struct lua_block) == 16, "aligned Lua allocations");

static struct lua_block *next_block(const struct lua_arena *arena, struct lua_block *block)
{
    unsigned char *next = (unsigned char *)(block + 1) + block->capacity;
    return next == arena->end ? NULL : (struct lua_block *)next;
}

static void arena_release(const struct lua_arena *arena, struct lua_block *block)
{
    block->available = true;
    for (struct lua_block *at = arena->first; at;) {
        struct lua_block *next = next_block(arena, at);
        if (at->available && next && next->available) {
            at->capacity += sizeof(*next) + next->capacity;
        } else {
            at = next;
        }
    }
}

static void *lua_allocate(void *opaque, void *pointer, size_t old_bytes, size_t bytes)
{
    const struct lua_arena *arena = opaque;
    struct lua_block *old = pointer ? (struct lua_block *)pointer - 1 : NULL;
    if (!bytes) {
        if (old) { arena_release(arena, old); }
        return NULL;
    }
    if (bytes > LUA_ARENA_BYTES - sizeof(struct lua_block)) { return NULL; }
    size_t capacity = (bytes + 15) & ~(size_t)15;
    if (old && capacity <= old->capacity) { return pointer; }
    for (struct lua_block *at = arena->first; at; at = next_block(arena, at)) {
        if (!at->available || at->capacity < capacity) { continue; }
        if (at->capacity - capacity >= sizeof(*at) + 16) {
            struct lua_block *tail = (void *)((unsigned char *)(at + 1) + capacity);
            *tail = (struct lua_block){at->capacity - capacity - sizeof(*at), true};
            at->capacity = capacity;
        }
        at->available = false;
        if (old) {
            memcpy(at + 1, pointer, old_bytes);
            arena_release(arena, old);
        }
        return at + 1;
    }
    return NULL;
}

int getc(FILE *file)
{
    unsigned char byte;
    return fread(&byte, 1, 1, file) == 1 ? byte : EOF;
}

_Noreturn void abort(void) { exit(134); }
_Noreturn void __assert_func(const char *file, int line, const char *function, const char *condition)
{
    fprintf(stderr, "Lua port assertion: %s:%d %s: %s\n", file, line, function ? function : "?", condition);
    abort();
}
clock_t ouros_lua_clock(void) { return (clock_t)((uint64_t)uos_time_us() * CLOCKS_PER_SEC / 1000000); }

/* Newlib's decimal conversion uses reentrant allocation hooks. */
static struct _reent lua_reent;
struct _reent *_impure_ptr = &lua_reent;
struct _reent *const _global_impure_ptr = &lua_reent;
void *_malloc_r(struct _reent *reent, size_t bytes)
{
    (void)reent;
    return malloc(bytes);
}
void *_calloc_r(struct _reent *reent, size_t count, size_t bytes)
{
    (void)reent;
    return calloc(count, bytes);
}
void *_realloc_r(struct _reent *reent, void *ptr, size_t bytes)
{
    (void)reent;
    return realloc(ptr, bytes);
}
void _free_r(struct _reent *reent, void *ptr)
{
    (void)reent;
    free(ptr);
}

/* Upstream interpreter with a small OurOS script host. */
static int save_text(lua_State *state)
{
    size_t path_bytes, bytes;
    const char *path = luaL_checklstring(state, 1, &path_bytes);
    const char *text = luaL_checklstring(state, 2, &bytes);
    if (path_bytes != strlen(path) || !dev_data_path(path) || bytes > 32768) {
        return luaL_error(state, "store requires a /data file and at most 32768 bytes");
    }
    if (uos_replace(path, text, bytes) != (int64_t)bytes || uos_sync()) { return luaL_error(state, "store failed"); }
    return 0;
}

static int read_text(lua_State *state)
{
    size_t path_bytes, bytes;
    const char *path = luaL_checklstring(state, 1, &path_bytes);
    if (path_bytes != strlen(path) || !dev_data_path(path)) { return luaL_error(state, "load requires a /data file"); }
    char *text = malloc(32768);
    if (!text) { return luaL_error(state, "out of memory"); }
    bool ok = dev_read(path, text, 32768, &bytes);
    if (ok) { lua_pushlstring(state, text, bytes); }
    free(text);
    return ok ? 1 : luaL_error(state, "load failed");
}

static int output(lua_State *state)
{
    size_t bytes;
    const char *text = luaL_checklstring(state, 1, &bytes);
    for (size_t at = 0; at < bytes;) {
        size_t count = bytes - at > 512 ? 512 : bytes - at;
        if (uos_write(text + at, count) != (int64_t)count) { return luaL_error(state, "write failed"); }
        at += count;
    }
    if (uos_puts("\n") != 1) { return luaL_error(state, "write failed"); }
    return 0;
}

static int assert_value(lua_State *state)
{
    if (!lua_toboolean(state, 1)) { return luaL_error(state, "%s", luaL_optstring(state, 2, "assertion failed")); }
    return lua_gettop(state);
}

static int register_libraries(lua_State *state)
{
    luaL_requiref(state, LUA_TABLIBNAME, luaopen_table, 1);
    lua_pop(state, 1);
    luaL_requiref(state, LUA_COLIBNAME, luaopen_coroutine, 1);
    lua_pop(state, 1);
    lua_register(state, "store_text", save_text);
    lua_register(state, "load_text", read_text);
    lua_register(state, "print", output);
    lua_register(state, "assert", assert_value);
    return 0;
}

int app_main(void)
{
    enum { SCRIPT_MAX = 32768 };
    char file[DEV_PATH];
    if (uos_argc() != 2 || uos_arg(1, file, sizeof(file)) <= 0) {
        uos_puts("Usage: LUA54.ELF SCRIPT\n");
        return 2;
    }
    size_t size;
    char *source = malloc(SCRIPT_MAX);
    if (!source || !dev_read(file, source, SCRIPT_MAX, &size)) {
        uos_puts("lua: could not open script\n");
        free(source);
        return 1;
    }
    int64_t address = uos_mmap(NULL, LUA_ARENA_BYTES, UOS_READ | UOS_WRITE, UOS_MAP_PRIVATE | UOS_MAP_ANON, 0, 0);
    if (address < 0) {
        free(source);
        uos_puts("lua: could not reserve heap\n");
        return 1;
    }
    struct lua_arena arena = {(void *)(uintptr_t)address, (void *)(uintptr_t)(address + LUA_ARENA_BYTES)};
    *arena.first = (struct lua_block){LUA_ARENA_BYTES - sizeof(*arena.first), true};
    lua_State *state = lua_newstate(lua_allocate, &arena);
    if (!state) {
        free(source);
        (void)uos_munmap(arena.first, LUA_ARENA_BYTES);
        uos_puts("lua: not enough memory to initialize\n");
        return 1;
    }
    lua_pushcfunction(state, register_libraries);
    int result = lua_pcall(state, 0, 0, 0);
    if (!result) { result = luaL_loadbufferx(state, source, size, file, "t"); }
    free(source);
    if (!result) { result = lua_pcall(state, 0, 0, 0); }
    if (result) {
        const char *message = lua_tostring(state, -1);
        uos_puts("lua: ");
        uos_puts(message ? message : "script error");
        uos_puts("\n");
    }
    lua_close(state);
    (void)uos_munmap(arena.first, LUA_ARENA_BYTES);
    return result ? 1 : 0;
}
