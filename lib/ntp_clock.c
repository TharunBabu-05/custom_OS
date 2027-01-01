#include "ntp_clock.h"

/* 64-bit arithmetic only (no 128-bit division in the kernel). */
static int64_t ticks_to_ns(uint64_t ticks, uint64_t hz)
{ return (int64_t)((ticks / hz) * (uint64_t)NTP_NS + (ticks % hz) * (uint64_t)NTP_NS / hz); }
static int64_t scale_ppb(int64_t ns, int64_t ppb)
{
    /* ns * ppb / 1e9 without overflow for days of ns and +-500 ppm. */
    int64_t whole = ns / NTP_NS, part = ns % NTP_NS;
    return whole * ppb + part * ppb / NTP_NS;
}
static int64_t applied_slew(const struct ntp_clock *c, int64_t elapsed_ns)
{
    int64_t limit = elapsed_ns / (1000000 / NTP_SLEW_PPM);
    if (c->slew_ns >= 0) { return c->slew_ns < limit ? c->slew_ns : limit; }
    return -c->slew_ns < limit ? c->slew_ns : -limit;
}

void ntp_clock_step(struct ntp_clock *c, int64_t unix_ns, uint64_t ticks, uint64_t hz)
{
    int64_t freq = c->set ? c->freq_ppb : 0;
    *c = (struct ntp_clock){
        .hz = hz, .base_ticks = ticks, .adjusted_ticks = ticks, .base_ns = unix_ns, .freq_ppb = freq, .set = hz != 0};
}

int64_t ntp_clock_read(const struct ntp_clock *c, uint64_t ticks)
{
    if (!c->set) { return 0; }
    if (ticks <= c->base_ticks) { return c->base_ns; }
    int64_t elapsed = ticks_to_ns(ticks - c->base_ticks, c->hz);
    return c->base_ns + elapsed + scale_ppb(elapsed, c->freq_ppb) + applied_slew(c, elapsed);
}

void ntp_clock_rebase(struct ntp_clock *c, uint64_t ticks)
{
    if (!c->set || ticks <= c->base_ticks) { return; }
    int64_t elapsed = ticks_to_ns(ticks - c->base_ticks, c->hz), slew = applied_slew(c, elapsed);
    c->base_ns += elapsed + scale_ppb(elapsed, c->freq_ppb) + slew;
    c->slew_ns -= slew;
    c->base_ticks = ticks;
}

void ntp_clock_adjust(struct ntp_clock *c, uint64_t ticks, int64_t offset_ns)
{
    if (!c->set) { return; }
    ntp_clock_rebase(c, ticks);
    uint64_t since = ticks > c->adjusted_ticks ? ticks - c->adjusted_ticks : 0;
    int64_t interval = ticks_to_ns(since, c->hz);
    /* The slew still pending will remove its part of the offset; the rest
     * built up from the rate error since the last adjustment. One ns of
     * offset per second is one ppb. Under a second carries no rate signal. */
    if (interval >= NTP_NS) {
        int64_t residual = offset_ns - c->slew_ns, seconds = interval / NTP_NS;
        int64_t freq = c->freq_ppb + residual / seconds / NTP_FREQ_GAIN;
        if (freq > NTP_FREQ_LIMIT_PPB) { freq = NTP_FREQ_LIMIT_PPB; }
        if (freq < -NTP_FREQ_LIMIT_PPB) { freq = -NTP_FREQ_LIMIT_PPB; }
        c->freq_ppb = freq;
    }
    c->slew_ns = offset_ns;
    c->adjusted_ticks = ticks;
}

void ntp_measure(int64_t t1, int64_t t2, int64_t t3, int64_t t4, int64_t *offset_ns, int64_t *delay_ns)
{
    *offset_ns = ((t2 - t1) + (t3 - t4)) / 2;
    *delay_ns = (t4 - t1) - (t3 - t2);
}

bool ntp_delay_accept(struct ntp_delay_filter *filter, int64_t delay_ns)
{
    if (delay_ns < 0) { return false; }
    filter->samples[filter->next] = delay_ns;
    filter->next = (filter->next + 1) % NTP_DELAY_HISTORY;
    if (filter->count < NTP_DELAY_HISTORY) { ++filter->count; }
    int64_t lowest = delay_ns;
    for (unsigned i = 0; i < filter->count; ++i) {
        if (filter->samples[i] < lowest) { lowest = filter->samples[i]; }
    }
    /* An extra 2 ms of round trip can contribute 1 ms of phase error.
     * Learn a sustained path change once the old observations have aged out. */
    return delay_ns - lowest <= 2000000;
}
