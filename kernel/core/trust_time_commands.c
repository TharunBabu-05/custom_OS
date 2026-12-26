#include "trust_time.h"
#include "console.h"
#include "cpu.h"
#include "ntp_clock.h"

/* clock keeps the sample's age and validity; wall is the disciplined time. */
static struct utc_clock clock;
static struct ntp_clock wall;
static struct trust_store anchors;
enum utc_source { UTC_OPERATOR, UTC_RTC, UTC_SNTP, UTC_NTP };
static enum utc_source source;

enum utc_result system_utc(struct utc_sample *sample)
{
    uint64_t ticks = timer_ticks();
    enum utc_result r = utc_clock_read(&clock, ticks, timer_frequency(), sample);
    if (r == UTC_OK && wall.set) { sample->seconds = (uint64_t)(ntp_clock_read(&wall, ticks) / NTP_NS); }
    return r;
}
bool system_utc_ns(int64_t *unix_ns)
{
    struct utc_sample now;
    if (system_utc(&now) != UTC_OK || !wall.set) { return false; }
    *unix_ns = ntp_clock_read(&wall, timer_ticks());
    return true;
}
enum trust_result system_trust_check(const unsigned char digest[32], uint64_t lower, uint64_t upper)
{
    struct utc_sample now;
    return trust_check(&anchors, digest, system_utc(&now) == UTC_OK ? &now : NULL, lower, upper);
}
static bool match(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}
static bool prefix(const char *text, const char *start)
{
    while (*start) {
        if (*text++ != *start++) { return false; }
    }
    return true;
}
static bool token(const char **line, char *out, unsigned length)
{
    const char *p = *line;
    for (unsigned i = 0; i < length; ++i) {
        if (!*p || *p == ' ') { return false; }
        out[i] = *p++;
    }
    if (*p && *p != ' ') { return false; }
    out[length] = 0;
    *line = p;
    return true;
}
static bool valid_range(const char *params, uint64_t *lower, uint64_t *upper)
{
    char date[UTC_TEXT_BYTES];
    if (*params++ != ' ' || !token(&params, date, 20) || !utc_parse(date, lower)) { return false; }
    if (*params++ != ' ' || !token(&params, date, 20) || *params || !utc_parse(date, upper)) { return false; }
    return *lower <= *upper;
}
static void show_utc(void)
{
    struct utc_sample now;
    enum utc_result r = system_utc(&now);
    if (r != UTC_OK) {
        console_write(
            r == UTC_STALE         ? "UTC expired. Set the current UTC again.\n"
                : r == UTC_COUNTER ? "UTC invalidated after a counter change. Set UTC again.\n"
                                   : "UTC unset. Use utc set <YYYY-MM-DDTHH:MM:SSZ>.\n");
        return;
    }
    char date[UTC_TEXT_BYTES];
    (void)utc_format(now.seconds, date);
    console_write("UTC ");
    console_write(date);
    console_write(
        source == UTC_RTC        ? " source=rtc"
            : source == UTC_SNTP ? " source=sntp"
            : source == UTC_NTP  ? " source=ntp"
                                 : " source=operator");
    console_write(" age_seconds=");
    console_u64(now.age);
    console_write(" remaining_seconds=");
    console_u64(now.remaining);
    console_write("\n");
}

static bool set_utc(uint64_t seconds, enum utc_source how)
{
    struct utc_sample now;
    if (system_utc(&now) == UTC_OK && seconds < now.seconds) {
        console_write("UTC would move backward. Use utc clear to correct it.\n");
        return false;
    }
    uint64_t ticks = timer_ticks();
    if (!utc_clock_set(&clock, seconds, ticks, timer_frequency())) {
        console_write("UTC clock unavailable.\n");
        return false;
    }
    ntp_clock_step(&wall, (int64_t)seconds * NTP_NS, ticks, timer_frequency());
    source = how;
    show_utc();
    return true;
}
bool system_utc_step_ns(int64_t unix_ns)
{
    int64_t now;
    if (unix_ns < (int64_t)UTC_FIRST_SET * NTP_NS || (system_utc_ns(&now) && unix_ns < now)) { return false; }
    uint64_t ticks = timer_ticks();
    if (!utc_clock_set(&clock, (uint64_t)(unix_ns / NTP_NS), ticks, timer_frequency())) { return false; }
    ntp_clock_step(&wall, unix_ns, ticks, timer_frequency());
    source = UTC_NTP;
    return true;
}
bool system_utc_discipline(int64_t offset_ns)
{
    int64_t now;
    if (!system_utc_ns(&now)) { return false; }
    uint64_t ticks = timer_ticks();
    ntp_clock_adjust(&wall, ticks, offset_ns);
    /* A fresh measurement renews the sample's lifetime. */
    if (!utc_clock_set(&clock, (uint64_t)(ntp_clock_read(&wall, ticks) / NTP_NS), ticks, timer_frequency())) {
        return false;
    }
    source = UTC_NTP;
    return true;
}
void system_utc_discipline_state(int64_t *freq_ppb, int64_t *slew_ns)
{
    *freq_ppb = wall.freq_ppb;
    *slew_ns = wall.slew_ns;
}
bool system_utc_set(uint64_t seconds, bool from_rtc) { return set_utc(seconds, from_rtc ? UTC_RTC : UTC_OPERATOR); }
bool system_utc_set_network(uint64_t seconds)
{
    struct utc_sample now;
    if (system_utc(&now) == UTC_OK && seconds > now.seconds && seconds - now.seconds > 300) {
        console_write("SNTP correction exceeds five minutes. Check the server or clear UTC at the monitor.\n");
        return false;
    }
    return set_utc(seconds, UTC_SNTP);
}
static void list_anchors(void)
{
    static const char digits[] = "0123456789abcdef";
    console_write("Trusted SHA-256 anchors=");
    console_u64(anchors.count);
    console_write("\n");
    for (unsigned i = 0; i < anchors.count; ++i) {
        const unsigned char *hash = anchors.anchors[i];
        for (unsigned j = 0; j < 32; ++j) {
            console_putc(digits[hash[j] >> 4]);
            console_putc(digits[hash[j] & 15]);
        }
        console_write("\n");
    }
}
bool trust_time_command(const char *line)
{
    if (match(line, "utc")) {
        show_utc();
        return true;
    }
    if (match(line, "utc clear")) {
        clock = (struct utc_clock){0};
        wall.set = false;
        console_write("UTC cleared.\n");
        return true;
    }
    if (prefix(line, "utc ")) {
        uint64_t seconds;
        if (prefix(line, "utc set ") && utc_parse(line + 8, &seconds) && seconds >= UTC_FIRST_SET) {
            (void)system_utc_set(seconds, false);
            return true;
        }
        console_write("Usage: utc set <YYYY-MM-DDTHH:MM:SSZ> (year 2000 or later) | utc clear\n");
        return true;
    }
    if (match(line, "trustlist")) {
        list_anchors();
        return true;
    }
    if (match(line, "trustclear")) {
        anchors = (struct trust_store){0};
        console_write("Trust anchors cleared.\n");
        return true;
    }
    if (match(line, "trustadd") || prefix(line, "trustadd ")) {
        unsigned char digest[32];
        if (!line[8] || !trust_parse_digest(line + 9, digest)) {
            console_write("Usage: trustadd <64 hex digits>\n");
            return true;
        }
        console_write(trust_store_add(&anchors, digest) ? "Anchor enrolled for this boot.\n" : "Trust store full.\n");
        return true;
    }
    if (match(line, "trustcheck") || prefix(line, "trustcheck ")) {
        unsigned char digest[32];
        char text[65];
        uint64_t lower, upper;
        const char *args = line + 10;
        if (*args++ != ' ' || !token(&args, text, 64) || !trust_parse_digest(text, digest) ||
            !valid_range(args, &lower, &upper)) {
            console_write("Usage: trustcheck <SHA-256> <not-before UTC> <not-after UTC>\n");
            return true;
        }
        static const char *const results[] = {
            "Anchor and UTC validity passed.\n", "Anchor is not enrolled.\n", "Trust check refused. Set UTC first.\n",
            "UTC falls outside the certificate validity window.\n"};
        console_write(results[system_trust_check(digest, lower, upper)]);
        return true;
    }
    return false;
}
