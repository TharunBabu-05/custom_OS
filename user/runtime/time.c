#include "time.h"
#include "libc.h"
#include "user.h"
#include "tz.h"

static const unsigned char month_days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
static bool leap(int year) { return year % 4 == 0 && (year % 100 != 0 || year % 400 == 0); }
static int year_days(int year)
{
    int n = year - 1;
    return 365 * n + n / 4 - n / 100 + n / 400;
}
static int month_size(int year, int month) { return month_days[month] + (month == 1 && leap(year)); }

time_t time(time_t *value)
{
    struct uos_utc_time now;
    time_t seconds = uos_utc_time(&now) == 0 && now.unix_seconds <= INT64_MAX ? (time_t)now.unix_seconds : -1;
    if (value) { *value = seconds; }
    return seconds;
}
struct tm *gmtime_r(const time_t *stamp, struct tm *out)
{
    if (!stamp || !out) { return NULL; }
    int64_t days = *stamp / 86400, seconds = *stamp % 86400;
    if (seconds < 0) {
        --days;
        seconds += 86400;
    }
    int64_t absolute = days + year_days(1970);
    if (absolute < 0 || absolute >= year_days(10000)) { return NULL; }
    int low = 1, high = 10000;
    while (low + 1 < high) {
        int mid = low + (high - low) / 2;
        if (year_days(mid) <= absolute) {
            low = mid;
        } else {
            high = mid;
        }
    }
    int day = (int)absolute - year_days(low), month = 0, week = (int)((days + 4) % 7);
    *out = (struct tm){
        .tm_sec = (int)(seconds % 60),
        .tm_min = (int)(seconds / 60 % 60),
        .tm_hour = (int)(seconds / 3600),
        .tm_year = low - 1900,
        .tm_wday = week < 0 ? week + 7 : week,
        .tm_yday = day};
    while (day >= month_size(low, month)) { day -= month_size(low, month++); }
    out->tm_mon = month;
    out->tm_mday = day + 1;
    return out;
}
struct tm *gmtime(const time_t *stamp)
{
    static struct tm result;
    return gmtime_r(stamp, &result);
}
/* TZ: tzset() reads it; localtime, mktime and strftime %Z/%z follow it. */
static struct tz_zone zone = {.std = "UTC", .dst = "UTC"};
char *tzname[2] = {zone.std, zone.dst};
long timezone;
int daylight;
void tzset(void)
{
    if (!tz_resolve(getenv("TZ"), &zone)) { (void)tz_resolve(NULL, &zone); }
    if (!zone.has_dst) { memcpy(zone.dst, zone.std, sizeof(zone.dst)); }
    timezone = -(long)zone.std_offset;
    daylight = zone.has_dst;
}
struct tm *localtime_r(const time_t *stamp, struct tm *out)
{
    if (!stamp || !out) { return NULL; }
    tzset();
    bool dst;
    int32_t offset = tz_offset_at(&zone, *stamp, &dst, NULL);
    time_t local = *stamp + offset;
    if (!gmtime_r(&local, out)) { return NULL; }
    out->tm_isdst = dst;
    return out;
}
struct tm *localtime(const time_t *stamp)
{
    static struct tm result;
    return localtime_r(stamp, &result);
}
static bool civil_seconds(const struct tm *value, time_t *out)
{
    int64_t year = (int64_t)value->tm_year + 1900 + value->tm_mon / 12;
    int month = value->tm_mon % 12;
    if (month < 0) {
        month += 12;
        --year;
    }
    if (year < 1 || year >= 10000) { return false; }
    int64_t days = year_days((int)year) - year_days(1970) + (int64_t)value->tm_mday - 1;
    for (int i = 0; i < month; ++i) { days += month_size((int)year, i); }
    *out = days * 86400 + (int64_t)value->tm_hour * 3600 + (int64_t)value->tm_min * 60 + value->tm_sec;
    return true;
}
time_t timegm(struct tm *value)
{
    time_t result;
    if (!value || !civil_seconds(value, &result)) { return -1; }
    return gmtime_r(&result, value) ? result : -1;
}
time_t mktime(struct tm *value)
{
    time_t local, result;
    int isdst;
    if (!value || !civil_seconds(value, &local)) { return -1; }
    tzset();
    if (!tz_local_to_utc(&zone, local, value->tm_isdst, &result, &isdst)) { return -1; }
    return localtime_r(&result, value) ? result : -1;
}

static const char *part(char kind, const struct tm *t, char out[32])
{
    static const char *const days[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static const char *const months[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                         "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    switch (kind) {
        case '%': return "%";
        case 'a': return t->tm_wday >= 0 && t->tm_wday < 7 ? days[t->tm_wday] : NULL;
        case 'b': return t->tm_mon >= 0 && t->tm_mon < 12 ? months[t->tm_mon] : NULL;
        case 'Z': return t->tm_isdst > 0 ? zone.dst : zone.std;
        case 'z': {
            int32_t offset = t->tm_isdst > 0 ? zone.dst_offset : zone.std_offset;
            int32_t size = offset < 0 ? -offset : offset;
            (void)snprintf(out, 32, "%c%02d%02d", offset < 0 ? '-' : '+', (int)(size / 3600), (int)(size / 60 % 60));
            break;
        }
        case 'e': (void)snprintf(out, 32, "%2d", t->tm_mday); break;
        case 'R': (void)snprintf(out, 32, "%02d:%02d", t->tm_hour, t->tm_min); break;
        case 's': {
            struct tm copy = *t;
            (void)snprintf(out, 32, "%lld", (long long)mktime(&copy));
            break;
        }
        case 'Y': (void)snprintf(out, 32, "%04d", t->tm_year + 1900); break;
        case 'y': (void)snprintf(out, 32, "%02d", (t->tm_year + 1900) % 100); break;
        case 'm': (void)snprintf(out, 32, "%02d", t->tm_mon + 1); break;
        case 'd': (void)snprintf(out, 32, "%02d", t->tm_mday); break;
        case 'H': (void)snprintf(out, 32, "%02d", t->tm_hour); break;
        case 'M': (void)snprintf(out, 32, "%02d", t->tm_min); break;
        case 'S': (void)snprintf(out, 32, "%02d", t->tm_sec); break;
        case 'j': (void)snprintf(out, 32, "%03d", t->tm_yday + 1); break;
        case 'w': (void)snprintf(out, 32, "%d", t->tm_wday); break;
        case 'F': (void)snprintf(out, 32, "%04d-%02d-%02d", t->tm_year + 1900, t->tm_mon + 1, t->tm_mday); break;
        case 'T': (void)snprintf(out, 32, "%02d:%02d:%02d", t->tm_hour, t->tm_min, t->tm_sec); break;
        default: return NULL;
    }
    return out;
}
size_t strftime(char *out, size_t capacity, const char *format, const struct tm *t)
{
    if (!out || !capacity || !format || !t || t->tm_year < -1899 || t->tm_year > 8099) { return 0; }
    size_t used = 0;
    tzset();
    while (*format) {
        char buffer[32] = {*format++, 0};
        const char *text = buffer;
        if (buffer[0] == '%') {
            text = part(*format, t, buffer);
            if (!text) { return 0; }
            ++format;
        }
        size_t bytes = strlen(text);
        if (bytes >= capacity - used) { return 0; }
        memcpy(out + used, text, bytes);
        used += bytes;
    }
    out[used] = 0;
    return used;
}
