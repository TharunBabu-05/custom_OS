#ifndef OUROS_TZ_H
#define OUROS_TZ_H
/* POSIX TZ rules and a compact table of named zones (task 591).
 * Offsets are seconds east of UTC. The table carries each zone's current
 * rule only, not its history: times before a rule change use today's rule. */
#include <stdbool.h>
#include <stdint.h>

enum { TZ_NAME_MAX = 15 };

struct tz_rule {
    char kind; /* 'J' (1..365, no February 29), 'D' (0..365) or 'M' (month.week.day) */
    int16_t day, month, week, wday;
    int32_t time; /* seconds after local midnight, -167h..167h */
};
struct tz_zone {
    char std[TZ_NAME_MAX + 1], dst[TZ_NAME_MAX + 1];
    int32_t std_offset, dst_offset;
    bool has_dst;
    struct tz_rule start, end;
};
struct tz_name {
    const char *name, *rule;
};
extern const struct tz_name tz_table[];

int64_t tz_days_from_civil(int year, int month, int day);
bool tz_parse(const char *spec, struct tz_zone *out);
const char *tz_lookup(const char *name);
/* NULL or "" is UTC; a leading ':' is skipped; names come from the table,
 * anything else must be a POSIX rule. */
bool tz_resolve(const char *tz, struct tz_zone *out);
int32_t tz_offset_at(const struct tz_zone *zone, int64_t utc, bool *dst, const char **name);
/* isdst < 0 lets the rules decide; a skipped local time maps forward. */
bool tz_local_to_utc(const struct tz_zone *zone, int64_t local, int isdst, int64_t *utc, int *out_isdst);
#endif
