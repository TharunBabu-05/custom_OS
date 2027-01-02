#ifndef OUROS_CDECL_H
#define OUROS_CDECL_H
/* ucdecl (task 706): C declarations in cdecl's English and back.
 *   char *(*f)(int)
 *   declare f as pointer to function (int) returning pointer to char
 * English: "declare NAME as" (or just a type), then a storage class,
 * "[QUALIFIERS] pointer to", "array [SIZE] of", "function [(PARAMETERS)]
 * returning", and a base type: qualifiers and type keywords, struct,
 * union or enum with a tag, or one typedef name. A parameter is
 * "NAME as TYPE", a TYPE, "void" or "...". Functions returning arrays or
 * functions and arrays of functions are refused, as cdecl refuses them.
 * The C written back is canonical: qualifiers before the type keywords,
 * "*" next to its declarator, and a space after each comma. */
#include <stdbool.h>
#include <stddef.h>

typedef bool (*cd_write)(void *context, const char *data, size_t bytes);

/* Explains one C declaration (a final ';' is allowed). On failure *error
 * says why. */
bool cd_explain(const char *c, size_t bytes, cd_write, void *context, const char **error);
/* Writes the C declaration for English. */
bool cd_declare(const char *english, size_t bytes, cd_write, void *context, const char **error);
/* One cdecl command, "explain C" or "declare NAME as ...": the answer and a
 * newline. */
bool cd_command(const char *line, size_t bytes, cd_write, void *context, const char **error);
#endif
