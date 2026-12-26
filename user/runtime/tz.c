/* POSIX TZ rules and a compact table of named zones (task 591).
 * Self-contained so the host tests build it unchanged. */
#include "tz.h"

/* Current rules as of 2026; no historical transitions. */
const struct tz_name tz_table[] = {
    {"UTC", "UTC0"},
    {"Etc/UTC", "UTC0"},
    {"GMT", "GMT0"},
    {"Europe/London", "GMT0BST,M3.5.0/1,M10.5.0"},
    {"Europe/Dublin", "GMT0IST,M3.5.0/1,M10.5.0"},
    {"Europe/Lisbon", "WET0WEST,M3.5.0/1,M10.5.0"},
    {"Europe/Paris", "CET-1CEST,M3.5.0,M10.5.0/3"},
    {"Europe/Berlin", "CET-1CEST,M3.5.0,M10.5.0/3"},
    {"Europe/Madrid", "CET-1CEST,M3.5.0,M10.5.0/3"},
    {"Europe/Rome", "CET-1CEST,M3.5.0,M10.5.0/3"},
    {"Europe/Amsterdam", "CET-1CEST,M3.5.0,M10.5.0/3"},
    {"Europe/Stockholm", "CET-1CEST,M3.5.0,M10.5.0/3"},
    {"Europe/Warsaw", "CET-1CEST,M3.5.0,M10.5.0/3"},
    {"Europe/Zurich", "CET-1CEST,M3.5.0,M10.5.0/3"},
    {"Europe/Athens", "EET-2EEST,M3.5.0/3,M10.5.0/4"},
    {"Europe/Helsinki", "EET-2EEST,M3.5.0/3,M10.5.0/4"},
    {"Europe/Kyiv", "EET-2EEST,M3.5.0/3,M10.5.0/4"},
    {"Europe/Istanbul", "<+03>-3"},
    {"Europe/Moscow", "MSK-3"},
    {"Africa/Cairo", "EET-2EEST,M4.5.5/0,M10.5.4/24"},
    {"Africa/Johannesburg", "SAST-2"},
    {"Africa/Lagos", "WAT-1"},
    {"Africa/Nairobi", "EAT-3"},
    {"Asia/Jerusalem", "IST-2IDT,M3.4.4/26,M10.5.0"},
    {"Asia/Tehran", "<+0330>-3:30"},
    {"Asia/Dubai", "<+04>-4"},
    {"Asia/Karachi", "PKT-5"},
    {"Asia/Kolkata", "IST-5:30"},
    {"Asia/Kathmandu", "<+0545>-5:45"},
    {"Asia/Dhaka", "<+06>-6"},
    {"Asia/Bangkok", "<+07>-7"},
    {"Asia/Jakarta", "WIB-7"},
    {"Asia/Shanghai", "CST-8"},
    {"Asia/Hong_Kong", "HKT-8"},
    {"Asia/Singapore", "<+08>-8"},
    {"Asia/Tokyo", "JST-9"},
    {"Asia/Seoul", "KST-9"},
    {"Australia/Perth", "AWST-8"},
    {"Australia/Darwin", "ACST-9:30"},
    {"Australia/Adelaide", "ACST-9:30ACDT,M10.1.0,M4.1.0/3"},
    {"Australia/Brisbane", "AEST-10"},
    {"Australia/Sydney", "AEST-10AEDT,M10.1.0,M4.1.0/3"},
    {"Australia/Melbourne", "AEST-10AEDT,M10.1.0,M4.1.0/3"},
    {"Pacific/Auckland", "NZST-12NZDT,M9.5.0,M4.1.0/3"},
    {"Pacific/Honolulu", "HST10"},
    {"America/Anchorage", "AKST9AKDT,M3.2.0,M11.1.0"},
    {"America/Los_Angeles", "PST8PDT,M3.2.0,M11.1.0"},
    {"America/Denver", "MST7MDT,M3.2.0,M11.1.0"},
    {"America/Phoenix", "MST7"},
    {"America/Chicago", "CST6CDT,M3.2.0,M11.1.0"},
    {"America/Mexico_City", "CST6"},
    {"America/New_York", "EST5EDT,M3.2.0,M11.1.0"},
    {"America/Toronto", "EST5EDT,M3.2.0,M11.1.0"},
    {"America/Halifax", "AST4ADT,M3.2.0,M11.1.0"},
    {"America/St_Johns", "NST3:30NDT,M3.2.0,M11.1.0"},
    {"America/Bogota", "<-05>5"},
    {"America/Lima", "<-05>5"},
    {"America/Santiago", "<-04>4<-03>,M9.1.6/24,M4.1.6/24"},
    {"America/Sao_Paulo", "<-03>3"},
    {"America/Argentina/Buenos_Aires", "<-03>3"},
    {0, 0},
};

static bool same(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}
static bool digit(char c) { return c >= '0' && c <= '9'; }
static bool alpha(char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); }
static bool leap(int64_t year) { return year % 4 == 0 && (year % 100 != 0 || year % 400 == 0); }

int64_t tz_days_from_civil(int year, int month, int day)
{
    int64_t y = (int64_t)year - (month <= 2);
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    int64_t yoe = y - era * 400;
    int64_t doy = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

static bool number(const char **text, int limit, int *out)
{
    if (!digit(**text)) { return false; }
    int value = 0;
    while (digit(**text)) {
        value = value * 10 + (*(*text)++ - '0');
        if (value > limit) { return false; }
    }
    *out = value;
    return true;
}
/* [+-]hh[:mm[:ss]] with hh at most max_hours; returns signed seconds. */
static bool clock_value(const char **text, int max_hours, int32_t *out)
{
    int sign = 1, hours, minutes = 0, seconds = 0;
    if (**text == '+' || **text == '-') { sign = *(*text)++ == '-' ? -1 : 1; }
    if (!number(text, max_hours, &hours)) { return false; }
    if (**text == ':') {
        ++*text;
        if (!number(text, 59, &minutes)) { return false; }
        if (**text == ':') {
            ++*text;
            if (!number(text, 59, &seconds)) { return false; }
        }
    }
    *out = sign * (hours * 3600 + minutes * 60 + seconds);
    return true;
}
static bool name(const char **text, char out[TZ_NAME_MAX + 1])
{
    const char *p = *text;
    unsigned n = 0;
    if (*p == '<') {
        ++p;
        while (*p && *p != '>') {
            if (!alpha(*p) && !digit(*p) && *p != '+' && *p != '-') { return false; }
            if (n == TZ_NAME_MAX) { return false; }
            out[n++] = *p++;
        }
        if (*p != '>') { return false; }
        ++p;
    } else {
        while (alpha(*p)) {
            if (n == TZ_NAME_MAX) { return false; }
            out[n++] = *p++;
        }
    }
    if (n < 3) { return false; }
    out[n] = 0;
    *text = p;
    return true;
}
static bool rule(const char **text, struct tz_rule *out)
{
    int a, b, c;
    *out = (struct tz_rule){.time = 7200};
    if (**text == 'J') {
        ++*text;
        if (!number(text, 365, &a) || a < 1) { return false; }
        out->kind = 'J';
        out->day = (int16_t)a;
    } else if (**text == 'M') {
        ++*text;
        if (!number(text, 12, &a) || a < 1 || *(*text)++ != '.') { return false; }
        if (!number(text, 5, &b) || b < 1 || *(*text)++ != '.') { return false; }
        if (!number(text, 6, &c)) { return false; }
        out->kind = 'M';
        out->month = (int16_t)a;
        out->week = (int16_t)b;
        out->wday = (int16_t)c;
    } else {
        if (!number(text, 365, &a)) { return false; }
        out->kind = 'D';
        out->day = (int16_t)a;
    }
    if (**text == '/') {
        ++*text;
        if (!clock_value(text, 167, &out->time)) { return false; }
    }
    return true;
}

bool tz_parse(const char *spec, struct tz_zone *out)
{
    if (!spec || !out) { return false; }
    struct tz_zone z = {0};
    const char *p = spec;
    int32_t west;
    if (!name(&p, z.std) || !clock_value(&p, 24, &west)) { return false; }
    z.std_offset = z.dst_offset = -west;
    if (*p) {
        if (!name(&p, z.dst)) { return false; }
        z.has_dst = true;
        z.dst_offset = z.std_offset + 3600;
        if (*p && *p != ',') {
            if (!clock_value(&p, 24, &west)) { return false; }
            z.dst_offset = -west;
        }
        if (*p == ',') {
            ++p;
            if (!rule(&p, &z.start) || *p++ != ',' || !rule(&p, &z.end) || *p) { return false; }
        } else if (*p) {
            return false;
        } else {
            /* No rules: the US rules, as most C libraries assume. */
            z.start = (struct tz_rule){.kind = 'M', .month = 3, .week = 2, .time = 7200};
            z.end = (struct tz_rule){.kind = 'M', .month = 11, .week = 1, .time = 7200};
        }
    }
    *out = z;
    return true;
}

const char *tz_lookup(const char *zone)
{
    if (!zone) { return 0; }
    for (const struct tz_name *n = tz_table; n->name; ++n) {
        if (same(n->name, zone)) { return n->rule; }
    }
    return 0;
}

bool tz_resolve(const char *tz, struct tz_zone *out)
{
    if (!tz || !*tz) { return tz_parse("UTC0", out); }
    if (*tz == ':') { ++tz; }
    const char *named = tz_lookup(tz);
    return tz_parse(named ? named : tz, out);
}

/* Local wall-clock seconds (in the offset in force before it) of a rule in a year. */
static int64_t transition(const struct tz_rule *r, int64_t year)
{
    int64_t jan1 = tz_days_from_civil((int)year, 1, 1), day;
    if (r->kind == 'J') {
        day = jan1 + r->day - 1 + (leap(year) && r->day >= 60);
    } else if (r->kind == 'D') {
        day = jan1 + r->day;
    } else {
        static const unsigned char sizes[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
        int64_t first = tz_days_from_civil((int)year, r->month, 1);
        int first_wday = (int)(((first % 7) + 11) % 7); /* 1970-01-01 was a Thursday */
        int mday = 1 + (r->wday - first_wday + 7) % 7 + (r->week - 1) * 7;
        int size = sizes[r->month - 1] + (r->month == 2 && leap(year));
        while (mday > size) { mday -= 7; }
        day = first + mday - 1;
    }
    return day * 86400 + r->time;
}
static int64_t year_of(int64_t seconds)
{
    int64_t days = seconds >= 0 ? seconds / 86400 : -((-seconds + 86399) / 86400);
    /* Inverse of tz_days_from_civil, year only. */
    days += 719468;
    int64_t era = (days >= 0 ? days : days - 146096) / 146097;
    int64_t doe = days - era * 146097;
    int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    int64_t mp = (5 * doy + 2) / 153;
    return yoe + era * 400 + (mp >= 10);
}
static bool in_dst(const struct tz_zone *z, int64_t utc)
{
    if (!z->has_dst) { return false; }
    int64_t year = year_of(utc + z->std_offset);
    int64_t start = transition(&z->start, year) - z->std_offset;
    int64_t end = transition(&z->end, year) - z->dst_offset;
    return start < end ? utc >= start && utc < end : !(utc >= end && utc < start);
}

int32_t tz_offset_at(const struct tz_zone *z, int64_t utc, bool *dst, const char **abbr)
{
    bool d = in_dst(z, utc);
    if (dst) { *dst = d; }
    if (abbr) { *abbr = d ? z->dst : z->std; }
    return d ? z->dst_offset : z->std_offset;
}

bool tz_local_to_utc(const struct tz_zone *z, int64_t local, int isdst, int64_t *utc, int *out_isdst)
{
    if (!z || !utc) { return false; }
    int64_t as_std = local - z->std_offset, as_dst = local - z->dst_offset, chosen;
    if (!z->has_dst) {
        chosen = as_std;
    } else {
        bool std_ok = !in_dst(z, as_std), dst_ok = in_dst(z, as_dst);
        if (std_ok && dst_ok) {
            chosen = isdst > 0 ? as_dst : as_std; /* the repeated hour */
        } else if (std_ok || dst_ok) {
            chosen = std_ok ? as_std : as_dst;
        } else {
            chosen = isdst > 0 ? as_dst : as_std; /* the skipped hour moves forward */
        }
    }
    *utc = chosen;
    if (out_isdst) { *out_isdst = in_dst(z, chosen); }
    return true;
}
