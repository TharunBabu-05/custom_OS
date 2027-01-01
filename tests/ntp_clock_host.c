/* Host tests for the disciplined wall clock (task 591). */
#include "host_assert.h"
#include "ntp_clock.h"
#include <stdio.h>
#include <stdlib.h>

enum { HZ = 62500000 };

static int64_t abs64(int64_t v) { return v < 0 ? -v : v; }
/* Counter ticks after true_ns of real time on a counter off by ppm. */
static uint64_t counter(int64_t true_ns, double ppm)
{ return (uint64_t)((double)true_ns * (1 + ppm / 1e6) * HZ / 1e9); }

/* Disciplines a clock whose counter is off by ppm, with +-jitter_ns
 * measurement noise; returns the largest |offset| over the last half. */
static int64_t discipline(double ppm, int64_t jitter_ns, int64_t poll_ns, unsigned polls, int64_t *freq)
{
    struct ntp_clock c = {0};
    const int64_t start = 1798761600LL * NTP_NS; /* 2027-01-01 */
    ntp_clock_step(&c, start, counter(0, ppm), HZ);
    int64_t worst = 0, last = start;
    srand(7);
    for (unsigned i = 1; i <= polls; ++i) {
        /* Readings between polls never go backward. */
        for (int64_t t = (i - 1) * poll_ns; t < i * poll_ns; t += poll_ns / 8) {
            int64_t now = ntp_clock_read(&c, counter(t, ppm));
            assert(now >= last);
            last = now;
        }
        int64_t t = i * poll_ns;
        uint64_t ticks = counter(t, ppm);
        int64_t error = start + t - ntp_clock_read(&c, ticks);
        if (i > polls / 2 && abs64(error) > worst) { worst = abs64(error); }
        int64_t noise = jitter_ns ? (int64_t)(rand() % (2 * jitter_ns + 1)) - jitter_ns : 0;
        ntp_clock_adjust(&c, ticks, error + noise);
    }
    *freq = c.freq_ppb;
    return worst;
}

int main(void)
{
    /* On-wire offset and delay: server 10 ms ahead, 4 ms each way, 1 ms turnaround. */
    int64_t offset, delay;
    ntp_measure(1000, 1000 + 4000000 + 10000000, 1000 + 5000000 + 10000000, 1000 + 9000000, &offset, &delay);
    assert(offset == 10000000 && delay == 8000000);

    /* A whole burst can have an extra 14 ms in one direction. Keep the
     * established clock correction until a low-delay observation returns. */
    struct ntp_delay_filter filter = {0};
    struct ntp_clock settled = {0};
    ntp_clock_step(&settled, 0, 0, HZ);
    settled.freq_ppb = 100000;
    assert(ntp_delay_accept(&filter, 400000));
    ntp_measure(0, 14200000, 14200000, 14400000, &offset, &delay);
    assert(offset == 7000000 && delay == 14400000);
    struct ntp_clock unfiltered = settled;
    ntp_clock_adjust(&unfiltered, counter(16 * NTP_NS, 0), offset);
    if (ntp_delay_accept(&filter, delay)) { ntp_clock_adjust(&settled, counter(16 * NTP_NS, 0), offset); }
    assert(settled.freq_ppb == 100000 && settled.slew_ns == 0);
    assert(
        ntp_clock_read(&unfiltered, counter(32 * NTP_NS, 0)) - ntp_clock_read(&settled, counter(32 * NTP_NS, 0)) >
        5000000);
    assert(ntp_delay_accept(&filter, 500000));
    assert(!ntp_delay_accept(&filter, -1));
    /* A permanent route change eventually becomes the new baseline. */
    for (unsigned i = 1; i < NTP_DELAY_HISTORY; ++i) { assert(!ntp_delay_accept(&filter, 14400000)); }
    assert(ntp_delay_accept(&filter, 14400000));

    /* Days without an adjustment neither overflow nor lose precision. */
    struct ntp_clock c = {0};
    ntp_clock_step(&c, 0, 0, HZ);
    c.freq_ppb = -400000;
    int64_t month = 30LL * 86400 * NTP_NS;
    assert(abs64(ntp_clock_read(&c, counter(month, 0)) - (month - month / 1000000000 * 400000)) < 1000);

    /* A 100 ms correction slews at 500 ppm: 5 ms after 10 s, all of it after 200 s. */
    ntp_clock_step(&c, 0, 0, HZ);
    c.freq_ppb = 0;
    ntp_clock_adjust(&c, 0, 100000000);
    assert(ntp_clock_read(&c, counter(10 * NTP_NS, 0)) == 10 * NTP_NS + 5000000);
    assert(ntp_clock_read(&c, counter(200 * NTP_NS, 0)) == 200 * NTP_NS + 100000000);
    assert(ntp_clock_read(&c, counter(300 * NTP_NS, 0)) == 300 * NTP_NS + 100000000);
    /* A backward correction slows the clock and never reverses it. */
    ntp_clock_step(&c, 0, 0, HZ);
    ntp_clock_adjust(&c, 0, -50000000);
    int64_t previous = 0;
    for (int64_t t = 0; t <= 120 * NTP_NS; t += NTP_NS / 4) {
        int64_t now = ntp_clock_read(&c, counter(t, 0));
        assert(now >= previous);
        previous = now;
    }
    assert(previous == 120 * NTP_NS - 50000000);
    /* Rebase keeps the reading and the pending slew. */
    ntp_clock_step(&c, 0, 0, HZ);
    ntp_clock_adjust(&c, 0, 20000000);
    int64_t before = ntp_clock_read(&c, counter(15 * NTP_NS, 0));
    ntp_clock_rebase(&c, counter(15 * NTP_NS, 0));
    assert(ntp_clock_read(&c, counter(15 * NTP_NS, 0)) == before && c.slew_ns == 12500000);
    assert(ntp_clock_read(&c, counter(40 * NTP_NS, 0)) == 40 * NTP_NS + 20000000);

    /* Discipline: counters 200 ppm slow, 150 ppm fast and exact, 16 s polls. */
    int64_t freq;
    int64_t worst = discipline(-200, 0, 16 * NTP_NS, 60, &freq);
    printf("200 ppm slow: worst offset %lld ns, frequency %lld ppb\n", (long long)worst, (long long)freq);
    assert(worst < 100000 && abs64(freq - 200000) < 2000);
    worst = discipline(150, 0, 16 * NTP_NS, 60, &freq);
    assert(worst < 100000 && abs64(freq + 150000) < 2000);
    /* With 1 ms of measurement noise the offset stays well under 5 ms. */
    worst = discipline(-200, 1000000, 16 * NTP_NS, 200, &freq);
    printf("200 ppm slow, 1 ms noise: worst offset %lld ns, frequency %lld ppb\n", (long long)worst, (long long)freq);
    assert(worst < 3000000 && abs64(freq - 200000) < 40000);
    worst = discipline(0, 1000000, 16 * NTP_NS, 200, &freq);
    assert(worst < 3000000);
    /* A rate error past the limit is held at 500 ppm. */
    (void)discipline(-900, 0, 16 * NTP_NS, 40, &freq);
    assert(freq == NTP_FREQ_LIMIT_PPB);
    printf(
        "PASS: NTP clock on-wire offset, 500 ppm slews both ways without going backward, and "
        "frequency discipline of 200 and 150 ppm counters with and without 1 ms noise.\n");
    return 0;
}
