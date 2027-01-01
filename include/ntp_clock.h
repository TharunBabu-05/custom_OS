#ifndef OS_NTP_CLOCK_H
#define OS_NTP_CLOCK_H
/* A disciplined wall clock (task 591). It counts nanoseconds of UTC from the
 * timer counter, corrected by a frequency offset, and removes a measured
 * phase offset by slewing at most NTP_SLEW_PPM instead of stepping, so it
 * never moves backward. */
#include <stdbool.h>
#include <stdint.h>

enum {
    NTP_SLEW_PPM = 500, /* phase corrections run at most this fast */
    NTP_FREQ_LIMIT_PPB = 500000, /* frequency corrections stay within +-500 ppm */
    NTP_FREQ_GAIN = 4, /* the frequency follows offset/interval over this many polls */
    NTP_DELAY_HISTORY = 8,
};
#define NTP_STEP_NS 128000000LL /* larger forward offsets step, as ntpd does */
#define NTP_NS 1000000000LL

struct ntp_clock {
    uint64_t hz, base_ticks, adjusted_ticks;
    int64_t base_ns, freq_ppb, slew_ns;
    bool set;
};

/* Shortest round-trip samples from recent polls. A temporary increase in
 * path delay makes the measured phase less reliable. */
struct ntp_delay_filter {
    int64_t samples[NTP_DELAY_HISTORY];
    unsigned next, count;
};

bool ntp_delay_accept(struct ntp_delay_filter *, int64_t delay_ns);

void ntp_clock_step(struct ntp_clock *, int64_t unix_ns, uint64_t ticks, uint64_t hz);
int64_t ntp_clock_read(const struct ntp_clock *, uint64_t ticks);
/* Fold the time since the base into it, keeping the reading unchanged. */
void ntp_clock_rebase(struct ntp_clock *, uint64_t ticks);
/* offset_ns = reference minus this clock, measured at ticks. Replaces the
 * pending phase correction and moves the frequency by offset/interval/GAIN. */
void ntp_clock_adjust(struct ntp_clock *, uint64_t ticks, int64_t offset_ns);

/* t1 client transmit, t2 server receive, t3 server transmit, t4 client receive. */
void ntp_measure(int64_t t1, int64_t t2, int64_t t3, int64_t t4, int64_t *offset_ns, int64_t *delay_ns);
#endif
