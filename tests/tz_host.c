/* Host tests for POSIX TZ rules and the compact zone table (task 591). */
#include "host_assert.h"
#include "tz.h"
#include <stdio.h>
#include <string.h>

/* 2026-03-08 and 2026-11-01 are the US DST changes; 2026-03-29 and
 * 2026-10-25 the EU ones; Sydney changes on 2026-04-05 and 2026-10-04. */
static int64_t utc(int year, int month, int day, int hour, int minute)
{ return tz_days_from_civil(year, month, day) * 86400 + hour * 3600 + minute * 60; }

static void offset(const struct tz_zone *z, int64_t t, int32_t want, bool dst, const char *abbr)
{
    bool is_dst;
    const char *name;
    int32_t got = tz_offset_at(z, t, &is_dst, &name);
    if (got != want || is_dst != dst || strcmp(name, abbr)) {
        fprintf(stderr, "at %lld: offset %d dst %d %s\n", (long long)t, got, is_dst, name);
    }
    assert(got == want && is_dst == dst && !strcmp(name, abbr));
}

int main(void)
{
    struct tz_zone z;
    /* UTC and fixed zones, including half and quarter hours. */
    assert(tz_parse("UTC0", &z) && !z.has_dst);
    offset(&z, 0, 0, false, "UTC");
    assert(tz_parse("IST-5:30", &z));
    offset(&z, utc(2026, 7, 1, 0, 0), 19800, false, "IST");
    assert(tz_parse("<+0545>-5:45", &z));
    offset(&z, utc(2026, 1, 1, 0, 0), 20700, false, "+0545");

    /* US Eastern: DST from 02:00 local on the second Sunday of March to
     * 02:00 local on the first Sunday of November. */
    assert(tz_parse("EST5EDT,M3.2.0,M11.1.0", &z) && z.has_dst);
    offset(&z, utc(2026, 3, 8, 6, 59), -18000, false, "EST");
    offset(&z, utc(2026, 3, 8, 7, 0), -14400, true, "EDT");
    offset(&z, utc(2026, 11, 1, 5, 59), -14400, true, "EDT");
    offset(&z, utc(2026, 11, 1, 6, 0), -18000, false, "EST");
    /* Without rules the US rules apply. */
    assert(tz_parse("PST8PDT", &z) && z.has_dst);
    offset(&z, utc(2026, 7, 4, 12, 0), -25200, true, "PDT");
    offset(&z, utc(2026, 12, 25, 12, 0), -28800, false, "PST");

    /* EU: last Sundays, at 01:00 UTC both ways. */
    assert(tz_parse("CET-1CEST,M3.5.0,M10.5.0/3", &z));
    offset(&z, utc(2026, 3, 29, 0, 59), 3600, false, "CET");
    offset(&z, utc(2026, 3, 29, 1, 0), 7200, true, "CEST");
    offset(&z, utc(2026, 10, 25, 0, 59), 7200, true, "CEST");
    offset(&z, utc(2026, 10, 25, 1, 0), 3600, false, "CET");

    /* Southern hemisphere: DST spans the new year. */
    assert(tz_parse("AEST-10AEDT,M10.1.0,M4.1.0/3", &z));
    offset(&z, utc(2026, 1, 15, 0, 0), 39600, true, "AEDT");
    offset(&z, utc(2026, 4, 4, 15, 59), 39600, true, "AEDT");
    offset(&z, utc(2026, 4, 4, 16, 0), 36000, false, "AEST");
    offset(&z, utc(2026, 10, 3, 15, 59), 36000, false, "AEST");
    offset(&z, utc(2026, 10, 3, 16, 0), 39600, true, "AEDT");

    /* Julian day forms: Jn never counts February 29; n does. */
    assert(tz_parse("XST3XDT,J60/0,J300/0", &z));
    offset(&z, utc(2028, 3, 1, 2, 59), -10800, false, "XST"); /* leap year: J60 is March 1 */
    offset(&z, utc(2028, 3, 1, 3, 0), -7200, true, "XDT");
    assert(tz_parse("XST3XDT,59/0,300/0", &z));
    offset(&z, utc(2028, 2, 29, 3, 0), -7200, true, "XDT"); /* n=59 is February 29 in a leap year */

    /* Explicit DST offset and negative/large rule times. */
    assert(tz_parse("LHST-10:30LHDT-11,M10.1.0,M4.1.0", &z));
    offset(&z, utc(2026, 1, 1, 0, 0), 39600, true, "LHDT");
    assert(tz_parse("EST5EDT,M3.2.0/-1,M11.1.0/26", &z));
    offset(&z, utc(2026, 3, 8, 3, 59), -18000, false, "EST");
    offset(&z, utc(2026, 3, 8, 4, 0), -14400, true, "EDT");

    /* Malformed specifications are refused. */
    static const char *const bad[] = {
        "",
        "E",
        "EST",
        "EST5EDT,M13.1.0,M11.1.0",
        "EST5EDT,M3.6.0,M11.1.0",
        "EST5EDT,M3.2.7,M11.1.0",
        "EST25",
        "<EST5",
        "EST5EDT,J0,J300",
        "EST5EDT,M3.2.0",
        "EST5EDT,M3.2.0/168,M11.1.0",
        "EST5EDT,366,1",
        "EST5:60"};
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        if (tz_parse(bad[i], &z)) { fprintf(stderr, "accepted %s\n", bad[i]); }
        assert(!tz_parse(bad[i], &z));
    }

    /* The compact table maps names to rules; ':' prefixes and unknown names. */
    assert(!strcmp(tz_lookup("America/New_York"), "EST5EDT,M3.2.0,M11.1.0"));
    assert(!strcmp(tz_lookup("Asia/Kolkata"), "IST-5:30"));
    assert(!tz_lookup("Mars/Olympus"));
    assert(tz_resolve(":Europe/Berlin", &z) && !strcmp(z.std, "CET"));
    assert(tz_resolve("Europe/London", &z));
    offset(&z, utc(2026, 7, 1, 12, 0), 3600, true, "BST");
    assert(tz_resolve(NULL, &z) && !z.has_dst && z.std_offset == 0 && !strcmp(z.std, "UTC"));
    assert(!tz_resolve("Mars/Olympus", &z));
    unsigned zones = 0;
    for (const struct tz_name *n = tz_table; n->name; ++n, ++zones) {
        if (!tz_parse(n->rule, &z)) { fprintf(stderr, "bad table rule %s\n", n->name); }
        assert(tz_parse(n->rule, &z));
    }
    assert(zones >= 30);

    /* Local time back to UTC: normal, the skipped hour and the repeated hour. */
    assert(tz_parse("EST5EDT,M3.2.0,M11.1.0", &z));
    int64_t out;
    int isdst;
    assert(tz_local_to_utc(&z, utc(2026, 7, 1, 12, 0), -1, &out, &isdst) && out == utc(2026, 7, 1, 16, 0) && isdst);
    /* 02:30 on 2026-03-08 does not exist; it maps one hour on (EDT). */
    assert(tz_local_to_utc(&z, utc(2026, 3, 8, 2, 30), -1, &out, &isdst) && out == utc(2026, 3, 8, 7, 30));
    /* 01:30 on 2026-11-01 happens twice: tm_isdst chooses. */
    assert(tz_local_to_utc(&z, utc(2026, 11, 1, 1, 30), 1, &out, &isdst) && out == utc(2026, 11, 1, 5, 30) && isdst);
    assert(tz_local_to_utc(&z, utc(2026, 11, 1, 1, 30), 0, &out, &isdst) && out == utc(2026, 11, 1, 6, 30) && !isdst);
    /* Every hour of two years round-trips. */
    for (int64_t t = utc(2026, 1, 1, 0, 0); t < utc(2028, 1, 1, 0, 0); t += 3600) {
        bool dst;
        const char *name;
        int32_t off = tz_offset_at(&z, t, &dst, &name);
        assert(tz_local_to_utc(&z, t + off, dst, &out, &isdst) && out == t && isdst == (int)dst);
    }
    assert(tz_days_from_civil(1970, 1, 1) == 0 && tz_days_from_civil(2000, 3, 1) == 11017);
    printf(
        "PASS: POSIX TZ rules (M, J and n forms, southern hemisphere, half hours), %u named zones, and "
        "local-to-UTC across the skipped and repeated DST hours.\n",
        zones);
    return 0;
}
