#ifndef OUROS_UNITS_H
#define OUROS_UNITS_H
/* Unit conversion (task 693) in exact rational arithmetic on lib/bigint.c:
 * no floating point, so results are correctly rounded to the digits asked
 * for. Units of length, mass, time, volume, speed, data and temperature
 * take SI prefixes (km, mg, ms, mL, kB, or kilometre), and data units the
 * IEC binary ones (KiB, Mibit). Plurals such as "miles" and "feet" are
 * understood. Temperatures are absolute (0 C is 273.15 K), not intervals.
 * The definitions are exact ones from NIST SP 811 and NIST Handbook 44,
 * except the parsec (648000/pi au), which is rounded to 17 digits. */
#include <stdbool.h>
#include <stddef.h>

enum { UN_DIGITS_MAX = 40, UN_RESULT_BYTES = 64 };
enum un_status { UN_OK, UN_BAD_NUMBER, UN_UNKNOWN_FROM, UN_UNKNOWN_TO, UN_MISMATCH };
enum un_kind { UN_LENGTH, UN_MASS, UN_TIME, UN_VOLUME, UN_SPEED, UN_DATA, UN_TEMPERATURE, UN_KINDS };

/* Converts a decimal value (such as "-40", "2.5e3") between two units and
 * writes it with digits significant digits (1..UN_DIGITS_MAX, half to even),
 * as printf's %.*g would lay it out, into out (UN_RESULT_BYTES). */
enum un_status un_convert(const char *value, const char *from, const char *to, unsigned digits, char *out);
/* Is name a unit, and of which kind? */
bool un_kind_of(const char *name, enum un_kind *kind);
const char *un_kind_name(enum un_kind);

typedef bool (*un_write)(void *context, const char *data, size_t bytes);
/* Lists the units of one kind, one line each: names, then the definition. */
bool un_list(enum un_kind, un_write, void *context);
#endif
