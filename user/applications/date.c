/* date: print the time in the TZ zone (task 591).
 *   date [-u] [-d UNIX_SECONDS | -l YYYY-MM-DDTHH:MM:SS] [+FORMAT]
 * -u prints UTC, -d formats a given instant and -l reads a local time
 * through mktime. TZ takes a zone name such as Europe/Berlin or a POSIX
 * rule such as EST5EDT,M3.2.0,M11.1.0. */
#include "libc.h"
#include "user.h"
#include <time.h>

static bool digits(const char **p, int count, int *out)
{
    int value = 0;
    for (int i = 0; i < count; ++i, ++*p) {
        if (**p < '0' || **p > '9') { return false; }
        value = value * 10 + (**p - '0');
    }
    *out = value;
    return true;
}
static bool local_time(const char *text, struct tm *out)
{
    int year, month, day, hour, minute, second;
    const char *p = text;
    if (!digits(&p, 4, &year) || *p++ != '-' || !digits(&p, 2, &month) || *p++ != '-' || !digits(&p, 2, &day) ||
        *p++ != 'T' || !digits(&p, 2, &hour) || *p++ != ':' || !digits(&p, 2, &minute) || *p++ != ':' ||
        !digits(&p, 2, &second) || *p) {
        return false;
    }
    *out = (struct tm){
        .tm_year = year - 1900,
        .tm_mon = month - 1,
        .tm_mday = day,
        .tm_hour = hour,
        .tm_min = minute,
        .tm_sec = second,
        .tm_isdst = -1};
    return true;
}

int app_main(void)
{
    char arg[96], format[96] = "%a %b %e %T %Z %Y", source[96] = {0};
    bool utc = false;
    char mode = 0;
    int argc = (int)uos_argc();
    for (int i = 1; i < argc; ++i) {
        if (uos_arg((unsigned)i, arg, sizeof(arg)) < 0) { return 2; }
        if (!strcmp(arg, "-u")) {
            utc = true;
        } else if ((!strcmp(arg, "-d") || !strcmp(arg, "-l")) && i + 1 < argc && !mode) {
            mode = arg[1];
            if (uos_arg((unsigned)++i, source, sizeof(source)) < 0) { return 2; }
        } else if (arg[0] == '+') {
            strlcpy(format, arg + 1, sizeof(format));
        } else {
            printf("Usage: date [-u] [-d UNIX_SECONDS | -l YYYY-MM-DDTHH:MM:SS] [+FORMAT]\n");
            return 2;
        }
    }
    time_t now;
    struct tm parts;
    if (mode == 'l') {
        if (!local_time(source, &parts) || (now = mktime(&parts)) == -1) {
            printf("date: bad local time %s\n", source);
            return 1;
        }
    } else if (mode == 'd') {
        char *end;
        now = (time_t)strtoll(source, &end, 10);
        if (!*source || *end) {
            printf("date: bad Unix time %s\n", source);
            return 1;
        }
    } else if ((now = time(NULL)) == -1) {
        printf("date: UTC is not set (use the monitor's utc command or SNTP)\n");
        return 1;
    }
    if (utc) { (void)uos_setenv("TZ", "UTC0"); }
    char out[160];
    if (!(utc ? gmtime_r(&now, &parts) : localtime_r(&now, &parts)) || !strftime(out, sizeof(out), format, &parts)) {
        printf("date: cannot format %lld\n", (long long)now);
        return 1;
    }
    printf("%s\n", out);
    return 0;
}
