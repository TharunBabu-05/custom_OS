#ifndef OUROS_INTTYPES_H
#define OUROS_INTTYPES_H
#include <stdint.h>
#include "libc.h"

/* The supported SDK targets are LP64. The compiler supplies the integer
 * types and width limits. Format prefixes follow those target types. */
#define PRId8 "d"
#define PRIi8 "i"
#define PRIo8 "o"
#define PRIu8 "u"
#define PRIx8 "x"
#define PRIX8 "X"
#define PRId16 PRId8
#define PRIi16 PRIi8
#define PRIo16 PRIo8
#define PRIu16 PRIu8
#define PRIx16 PRIx8
#define PRIX16 PRIX8
#define PRId32 PRId8
#define PRIi32 PRIi8
#define PRIo32 PRIo8
#define PRIu32 PRIu8
#define PRIx32 PRIx8
#define PRIX32 PRIX8
#if __SIZEOF_LONG__ == 8
#define OUROS_I64_PREFIX "l"
#else
#define OUROS_I64_PREFIX "ll"
#endif
#define PRId64 OUROS_I64_PREFIX "d"
#define PRIi64 OUROS_I64_PREFIX "i"
#define PRIo64 OUROS_I64_PREFIX "o"
#define PRIu64 OUROS_I64_PREFIX "u"
#define PRIx64 OUROS_I64_PREFIX "x"
#define PRIX64 OUROS_I64_PREFIX "X"
#define PRIdPTR PRId64
#define PRIiPTR PRIi64
#define PRIoPTR PRIo64
#define PRIuPTR PRIu64
#define PRIxPTR PRIx64
#define PRIXPTR PRIX64
#define PRIdMAX PRId64
#define PRIiMAX PRIi64
#define PRIoMAX PRIo64
#define PRIuMAX PRIu64
#define PRIxMAX PRIx64
#define PRIXMAX PRIX64
#define SCNd8 "hhd"
#define SCNi8 "hhi"
#define SCNo8 "hho"
#define SCNu8 "hhu"
#define SCNx8 "hhx"
#define SCNd16 "hd"
#define SCNi16 "hi"
#define SCNo16 "ho"
#define SCNu16 "hu"
#define SCNx16 "hx"
#define SCNd32 "d"
#define SCNi32 "i"
#define SCNo32 "o"
#define SCNu32 "u"
#define SCNx32 "x"
#define SCNd64 PRId64
#define SCNi64 PRIi64
#define SCNo64 PRIo64
#define SCNu64 PRIu64
#define SCNx64 PRIx64
#define SCNdPTR SCNd64
#define SCNiPTR SCNi64
#define SCNoPTR SCNo64
#define SCNuPTR SCNu64
#define SCNxPTR SCNx64
#define SCNdMAX SCNd64
#define SCNiMAX SCNi64
#define SCNoMAX SCNo64
#define SCNuMAX SCNu64
#define SCNxMAX SCNx64
#define PRIdLEAST8 PRId8
#define PRIiLEAST8 PRIi8
#define PRIoLEAST8 PRIo8
#define PRIuLEAST8 PRIu8
#define PRIxLEAST8 PRIx8
#define PRIXLEAST8 PRIX8
#define PRIdLEAST16 PRId16
#define PRIiLEAST16 PRIi16
#define PRIoLEAST16 PRIo16
#define PRIuLEAST16 PRIu16
#define PRIxLEAST16 PRIx16
#define PRIXLEAST16 PRIX16
#define PRIdLEAST32 PRId32
#define PRIiLEAST32 PRIi32
#define PRIoLEAST32 PRIo32
#define PRIuLEAST32 PRIu32
#define PRIxLEAST32 PRIx32
#define PRIXLEAST32 PRIX32
#define PRIdLEAST64 PRId64
#define PRIiLEAST64 PRIi64
#define PRIoLEAST64 PRIo64
#define PRIuLEAST64 PRIu64
#define PRIxLEAST64 PRIx64
#define PRIXLEAST64 PRIX64
#define PRIdFAST8 PRId32
#define PRIiFAST8 PRIi32
#define PRIoFAST8 PRIo32
#define PRIuFAST8 PRIu32
#define PRIxFAST8 PRIx32
#define PRIXFAST8 PRIX32
#define PRIdFAST16 PRId32
#define PRIiFAST16 PRIi32
#define PRIoFAST16 PRIo32
#define PRIuFAST16 PRIu32
#define PRIxFAST16 PRIx32
#define PRIXFAST16 PRIX32
#define PRIdFAST32 PRId32
#define PRIiFAST32 PRIi32
#define PRIoFAST32 PRIo32
#define PRIuFAST32 PRIu32
#define PRIxFAST32 PRIx32
#define PRIXFAST32 PRIX32
#define PRIdFAST64 PRId64
#define PRIiFAST64 PRIi64
#define PRIoFAST64 PRIo64
#define PRIuFAST64 PRIu64
#define PRIxFAST64 PRIx64
#define PRIXFAST64 PRIX64
#define SCNdLEAST8 SCNd8
#define SCNiLEAST8 SCNi8
#define SCNoLEAST8 SCNo8
#define SCNuLEAST8 SCNu8
#define SCNxLEAST8 SCNx8
#define SCNdLEAST16 SCNd16
#define SCNiLEAST16 SCNi16
#define SCNoLEAST16 SCNo16
#define SCNuLEAST16 SCNu16
#define SCNxLEAST16 SCNx16
#define SCNdLEAST32 SCNd32
#define SCNiLEAST32 SCNi32
#define SCNoLEAST32 SCNo32
#define SCNuLEAST32 SCNu32
#define SCNxLEAST32 SCNx32
#define SCNdLEAST64 SCNd64
#define SCNiLEAST64 SCNi64
#define SCNoLEAST64 SCNo64
#define SCNuLEAST64 SCNu64
#define SCNxLEAST64 SCNx64
#if INT_FAST8_MAX == INT8_MAX
#define OUROS_FAST8_PREFIX "hh"
#else
#define OUROS_FAST8_PREFIX ""
#endif
#if INT_FAST16_MAX == INT16_MAX
#define OUROS_FAST16_PREFIX "h"
#else
#define OUROS_FAST16_PREFIX ""
#endif
#define SCNdFAST8 OUROS_FAST8_PREFIX "d"
#define SCNiFAST8 OUROS_FAST8_PREFIX "i"
#define SCNoFAST8 OUROS_FAST8_PREFIX "o"
#define SCNuFAST8 OUROS_FAST8_PREFIX "u"
#define SCNxFAST8 OUROS_FAST8_PREFIX "x"
#define SCNdFAST16 OUROS_FAST16_PREFIX "d"
#define SCNiFAST16 OUROS_FAST16_PREFIX "i"
#define SCNoFAST16 OUROS_FAST16_PREFIX "o"
#define SCNuFAST16 OUROS_FAST16_PREFIX "u"
#define SCNxFAST16 OUROS_FAST16_PREFIX "x"
#define SCNdFAST32 SCNd32
#define SCNiFAST32 SCNi32
#define SCNoFAST32 SCNo32
#define SCNuFAST32 SCNu32
#define SCNxFAST32 SCNx32
#define SCNdFAST64 SCNd64
#define SCNiFAST64 SCNi64
#define SCNoFAST64 SCNo64
#define SCNuFAST64 SCNu64
#define SCNxFAST64 SCNx64

typedef struct {
    intmax_t quot, rem;
} imaxdiv_t;
static inline intmax_t imaxabs(intmax_t n) { return n < 0 ? -n : n; }
static inline imaxdiv_t imaxdiv(intmax_t n, intmax_t d)
{
    imaxdiv_t value = {n / d, n % d};
    return value;
}
static inline intmax_t strtoimax(const char *text, char **end, int base) { return strtoll(text, end, base); }
static inline uintmax_t strtoumax(const char *text, char **end, int base) { return strtoull(text, end, base); }
#endif
