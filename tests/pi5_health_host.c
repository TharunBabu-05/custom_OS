#include "dt_property.h"
#include "platform_health.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

enum reply {
    VALID,
    SHORT_RTC,
    NO_REPLY,
    WRONG_ADDRESS,
    BAD_LENGTH,
    BAD_SELECTOR,
    REFUSED,
    UNSUPPORTED,
    STALE_TIME,
    READ_TIMEOUT,
    ENABLE_FLAGS,
    SET_ACK,
    SHORT_ZERO_SELECTOR,
    ZERO_SELECTOR,
    STALE_ALARM,
    STALE_ENABLE,
    ENABLE_TIMEOUT,
    STICKY_PENDING,
    SET_SHORT_ZERO_SELECTOR,
    SET_ACK_NO_PAYLOAD,
    SET_WRONG_SELECTOR,
    SET_NO_EFFECT
};
static _Alignas(16) uint32_t message[PI5_MESSAGE_WORDS];
static struct pi5_mailbox mailbox = {.message = message, .bus_address = 0xc0080000};
static enum reply mode;
static bool pending, tx_full, frozen_counter;
static unsigned writes, barriers, reads;
static uint32_t rtc_time = 1795341600, alarm_time = 1796000000, alarm_enabled = 1, alarm_pending;
static uint32_t reboot_flags = 0x10;
static unsigned alarm_mutations;
static uint64_t count;

static uint32_t read_reg(uintptr_t base, unsigned offset)
{
    assert(base == 0x1000);
    switch (offset) {
        case 0x18: return pending ? 0 : 1u << 30;
        case 0x38: return tx_full ? 1u << 31 : 0;
        case 0:
            assert(pending);
            ++reads;
            pending = false;
            return mode == WRONG_ADDRESS ? 0xc0080009 : 0xc0080008;
        default: assert(false); return 0;
    }
}

static void write_reg(uintptr_t base, unsigned offset, uint32_t word)
{
    assert(base == 0x1000 && offset == 0x20 && word == 0xc0080008 && !pending && !tx_full);
    if (message[2] == 0x30020) {
        assert(message[0] == 160 && message[3] == 136 && message[4] == 4 && !message[39]);
        ++writes;
        if (mode == NO_REPLY) { return; }
        message[1] = 0x80000000;
        message[4] = mode == BAD_LENGTH ? 0x80000004 : 0x80000088;
        message[6] = 0;
        message[7] = 0x44332211;
        pending = true;
        return;
    }
    assert(barriers > 0 && message[1] == 0 && message[4] == 0);
    bool rtc = message[2] == 0x38087 || message[2] == 0x30087;
    bool reboot = message[2] == 0x38064 || message[2] == 0x30064;
    bool set = message[2] == 0x38087 || message[2] == 0x38064;
    unsigned selector = message[5];
    assert(
        (rtc ? selector <= 3
             : reboot && set ? selector == (reboot_flags | 1u)
                             : selector == 0) &&
        (set || !message[6]));
    assert(message[2] == 0x30046 || rtc || reboot);
    assert(message[3] == (rtc ? 8u : 4u) && message[0] == (rtc ? 32u : 28u) && message[rtc ? 7 : 6] == 0);
    ++writes;
    if (mode == NO_REPLY || mode == WRONG_ADDRESS || (mode == READ_TIMEOUT && !set) ||
        (mode == ENABLE_TIMEOUT && !set && selector == 3 && alarm_enabled)) {
        pending = mode == WRONG_ADDRESS;
        return;
    }
    message[1] = mode == REFUSED ? 0x80000001 : 0x80000000;
    uint32_t reply_bytes = message[3];
    if (mode == SHORT_RTC || mode == SHORT_ZERO_SELECTOR) { reply_bytes = 4; }
    if (mode == SET_SHORT_ZERO_SELECTOR && set) { reply_bytes = 4; }
    if ((mode == SET_ACK || mode == SET_ACK_NO_PAYLOAD) && set) { reply_bytes = 0; }
    if (mode == BAD_LENGTH) { reply_bytes = 3; }
    message[4] = mode == UNSUPPORTED ? 0 : 0x80000000 | reply_bytes;
    if (rtc) {
        message[5] = mode == BAD_SELECTOR ? selector ^ 1 : selector;
        if (mode == SHORT_ZERO_SELECTOR || mode == ZERO_SELECTOR) { message[5] = 0; }
        if (set && mode == SET_SHORT_ZERO_SELECTOR) { message[5] = 0; }
        if (set && (mode == SET_ACK_NO_PAYLOAD || mode == SET_WRONG_SELECTOR)) { message[5] = 4; }
        if (set && mode != REFUSED && mode != UNSUPPORTED && mode != SET_NO_EFFECT && mode != SET_WRONG_SELECTOR) {
            if (!selector && mode != STALE_TIME) { rtc_time = message[6]; }
            if (selector) { ++alarm_mutations; }
            if (selector == 1 && mode != STALE_ALARM) { alarm_time = message[6]; }
            if (selector == 2) {
                assert(message[6] == 1);
                if (mode != STICKY_PENDING) { alarm_pending = 0; }
            }
            if (selector == 3) {
                assert(message[6] <= 1);
                alarm_enabled = message[6];
            }
        }
        if (!set) {
            const uint32_t registers[] = {rtc_time, alarm_time, alarm_pending, alarm_enabled};
            if (reply_bytes == 4) {
                message[5] = registers[selector];
                message[6] = 0xdeadbeefu;
            } else {
                message[6] = registers[selector];
                if (selector == 3 && mode == ENABLE_FLAGS) { message[6] = 2; }
                if (selector == 3 && mode == STALE_ENABLE) { message[6] = 0; }
            }
        }
    } else if (reboot) {
        if (set && mode != REFUSED && mode != UNSUPPORTED && mode != SET_NO_EFFECT) { reboot_flags = selector; }
        message[5] = reboot_flags;
    } else {
        message[5] = 0x10001;
    }
    pending = true;
}

static uint64_t ticks(void) { return frozen_counter ? count : count++; }
static void barrier(void) { ++barriers; }
static const struct pi5_mailbox_io io = {read_reg, write_reg, ticks, barrier};

static void mailbox_test(void)
{
    uint32_t value = 0;
    assert(pi5_property_read(&mailbox, &io, 0x1000, 4, PI5_RTC_TIME, &value) == PI5_REPLY_OK && value == 1795341600);
    mode = SHORT_RTC;
    value = 42;
    assert(pi5_property_read(&mailbox, &io, 0x1000, 4, PI5_RTC_TIME, &value) == PI5_REPLY_OK && value == 1795341600);
    mode = VALID;
    assert(pi5_property_read(&mailbox, &io, 0x1000, 4, PI5_THROTTLED, &value) == PI5_REPLY_OK && value == 0x10001);
    assert(writes == 3 && reads == 3 && barriers == 6);
    value = 42;
    mode = BAD_LENGTH;
    assert(pi5_property_read(&mailbox, &io, 0x1000, 4, PI5_RTC_TIME, &value) == PI5_REPLY_INVALID);
    mode = BAD_SELECTOR;
    assert(pi5_property_read(&mailbox, &io, 0x1000, 4, PI5_RTC_TIME, &value) == PI5_REPLY_INVALID);
    mode = REFUSED;
    assert(pi5_property_read(&mailbox, &io, 0x1000, 4, PI5_RTC_TIME, &value) == PI5_REPLY_REJECTED);
    mode = UNSUPPORTED;
    assert(pi5_property_read(&mailbox, &io, 0x1000, 4, PI5_THROTTLED, &value) == PI5_REPLY_REJECTED);
    assert(value == 42 && !mailbox.blocked);

    unsigned last_write = writes, last_read = reads;
    pending = true;
    assert(pi5_property_read(&mailbox, &io, 0x1000, 4, PI5_RTC_TIME, &value) == PI5_REPLY_BUSY);
    pending = false;
    tx_full = true;
    assert(pi5_property_read(&mailbox, &io, 0x1000, 4, PI5_RTC_TIME, &value) == PI5_REPLY_BUSY);
    tx_full = false;
    assert(pi5_property_read(&mailbox, &io, 0x1000, 0, PI5_RTC_TIME, &value) == PI5_REPLY_INVALID);
    assert(writes == last_write && reads == last_read);

    mode = NO_REPLY;
    assert(pi5_property_read(&mailbox, &io, 0x1000, 4, PI5_RTC_TIME, &value) == PI5_REPLY_TIMEOUT);
    pending = true; /* Simulate a late completion received after the deadline. */
    assert(pi5_property_read(&mailbox, &io, 0x1000, 4, PI5_THROTTLED, &value) == PI5_REPLY_BLOCKED);
    assert(pending && reads == last_read && writes == last_write + 1 && value == 42);
    pending = false;
    mailbox.blocked = false;
    mode = WRONG_ADDRESS;
    assert(pi5_property_read(&mailbox, &io, 0x1000, 4, PI5_RTC_TIME, &value) == PI5_REPLY_MISMATCH);
    assert(mailbox.blocked && value == 42);
    mailbox.blocked = false;
    mode = NO_REPLY;
    frozen_counter = true;
    assert(pi5_property_read(&mailbox, &io, 0x1000, 4, PI5_RTC_TIME, &value) == PI5_REPLY_TIMEOUT);
}

static void clock_test(void)
{
    mailbox.blocked = false;
    frozen_counter = false;
    mode = VALID;
    unsigned before = writes;
    uint32_t value = 42;
    assert(pi5_rtc_set_time(&mailbox, &io, 0x1000, 4, 0, &value) == PI5_REPLY_INVALID);
    assert(value == 42 && writes == before);
    assert(pi5_rtc_set_time(&mailbox, &io, 0x1000, 4, 1796000000, &value) == PI5_REPLY_OK);
    assert(value == 1796000000 && writes == before + 2 && rtc_time == value);
    mode = SET_ACK;
    assert(pi5_rtc_set_time(&mailbox, &io, 0x1000, 4, 1796000000, &value) == PI5_REPLY_OK && value == 1796000000);
    mode = SHORT_RTC;
    assert(pi5_property_read(&mailbox, &io, 0x1000, 4, PI5_RTC_ALARM, &value) == PI5_REPLY_OK && value == 1796000000);
    assert(pi5_property_read(&mailbox, &io, 0x1000, 4, PI5_RTC_ALARM_ENABLE, &value) == PI5_REPLY_OK && value == 1);
    mode = ZERO_SELECTOR;
    assert(pi5_property_read(&mailbox, &io, 0x1000, 4, PI5_RTC_ALARM_ENABLE, &value) == PI5_REPLY_OK && value == 1);
    mode = ENABLE_FLAGS;
    assert(pi5_property_read(&mailbox, &io, 0x1000, 4, PI5_RTC_ALARM_ENABLE, &value) == PI5_REPLY_OK && value == 0);
    mode = SHORT_ZERO_SELECTOR;
    assert(pi5_property_read(&mailbox, &io, 0x1000, 4, PI5_RTC_ALARM, &value) == PI5_REPLY_OK && value == 1796000000);
    assert(pi5_property_read(&mailbox, &io, 0x1000, 4, PI5_RTC_ALARM_ENABLE, &value) == PI5_REPLY_OK && value == 1);
    mode = REFUSED;
    before = writes;
    assert(pi5_rtc_set_time(&mailbox, &io, 0x1000, 4, 1796000100, &value) == PI5_REPLY_REJECTED);
    assert(value == 1 && writes == before + 1 && rtc_time == 1796000000);
    mode = STALE_TIME;
    assert(pi5_rtc_set_time(&mailbox, &io, 0x1000, 4, 1796000100, &value) == PI5_REPLY_INVALID);
    assert(value == 1 && writes == before + 3 && rtc_time == 1796000000);
    mode = READ_TIMEOUT;
    assert(pi5_rtc_set_time(&mailbox, &io, 0x1000, 4, 1796000100, &value) == PI5_REPLY_TIMEOUT);
    assert(value == 1 && writes == before + 5 && mailbox.blocked);
    assert(pi5_rtc_set_time(&mailbox, &io, 0x1000, 4, 1796000100, &value) == PI5_REPLY_BLOCKED && writes == before + 5);
}

static void alarm_test(void)
{
    mailbox.blocked = false;
    mode = SET_ACK;
    uint32_t value = 42;
    const uint32_t now = rtc_time;
    assert(pi5_rtc_arm_alarm(&mailbox, &io, 0x1000, 4, now, false, &value) == PI5_REPLY_ALARM_TIME);
    assert(pi5_rtc_arm_alarm(&mailbox, &io, 0x1000, 4, UINT32_MAX, true, &value) == PI5_REPLY_ALARM_TIME);
    assert(pi5_rtc_arm_alarm(&mailbox, &io, 0x1000, 4, 60, true, &value) == PI5_REPLY_ALARM_ACTIVE);
    assert(value == 42 && !alarm_mutations && alarm_enabled);

    alarm_pending = 1;
    assert(pi5_property_read(&mailbox, &io, 0x1000, 4, PI5_RTC_ALARM_PENDING, &value) == PI5_REPLY_OK && value == 1);
    assert(pi5_rtc_disable_alarm(&mailbox, &io, 0x1000, 4) == PI5_REPLY_OK && !alarm_enabled && !alarm_pending);
    rtc_time = 34;
    assert(
        pi5_rtc_arm_alarm(&mailbox, &io, 0x1000, 4, now + 90, false, &value) == PI5_REPLY_ALARM_TIME && !alarm_enabled);
    assert(
        pi5_rtc_arm_alarm(&mailbox, &io, 0x1000, 4, 60, true, &value) == PI5_REPLY_OK && value == 94 && alarm_enabled);
    assert(rtc_time == 34);
    assert(pi5_rtc_disable_alarm(&mailbox, &io, 0x1000, 4) == PI5_REPLY_OK);
    rtc_time = now;
    mode = STICKY_PENDING;
    alarm_pending = 1;
    assert(pi5_rtc_disable_alarm(&mailbox, &io, 0x1000, 4) == PI5_REPLY_INVALID && !alarm_enabled);
    assert(pi5_rtc_arm_alarm(&mailbox, &io, 0x1000, 4, 60, true, &value) == PI5_REPLY_INVALID);
    assert(!alarm_enabled && alarm_pending && alarm_time == 94 && value == 94);
    mode = SET_SHORT_ZERO_SELECTOR;
    assert(pi5_rtc_arm_alarm(&mailbox, &io, 0x1000, 4, 60, true, &value) == PI5_REPLY_OK);
    assert(value == now + 60 && value == alarm_time && alarm_enabled);
    assert(pi5_property_read(&mailbox, &io, 0x1000, 4, PI5_RTC_ALARM_PENDING, &value) == PI5_REPLY_OK && !value);
    assert(pi5_rtc_disable_alarm(&mailbox, &io, 0x1000, 4) == PI5_REPLY_OK);
    mode = SET_ACK_NO_PAYLOAD;
    assert(pi5_rtc_arm_alarm(&mailbox, &io, 0x1000, 4, now + 90, false, &value) == PI5_REPLY_OK && value == now + 90);
    assert(pi5_rtc_disable_alarm(&mailbox, &io, 0x1000, 4) == PI5_REPLY_OK);

    mode = SET_WRONG_SELECTOR;
    assert(pi5_rtc_arm_alarm(&mailbox, &io, 0x1000, 4, 60, true, &value) == PI5_REPLY_INVALID);
    assert(mailbox.trace.received && mailbox.trace.set && mailbox.trace.property == PI5_RTC_ALARM_PENDING);
    assert(mailbox.trace.selector == 4 && mailbox.trace.tag_status == 0x80000008 && !alarm_enabled);
    mode = SET_NO_EFFECT;
    assert(pi5_rtc_arm_alarm(&mailbox, &io, 0x1000, 4, 60, true, &value) == PI5_REPLY_INVALID);
    assert(mailbox.trace.readback_mismatch && mailbox.trace.property == PI5_RTC_ALARM && !alarm_enabled);
    assert(mailbox.trace.expected == now + 60 && mailbox.trace.value == now + 90 && value == now + 90);
    mode = STALE_ALARM;
    assert(pi5_rtc_arm_alarm(&mailbox, &io, 0x1000, 4, 60, true, &value) == PI5_REPLY_INVALID);
    assert(!alarm_enabled && value == now + 90);
    mode = STALE_ENABLE;
    assert(pi5_rtc_arm_alarm(&mailbox, &io, 0x1000, 4, 60, true, &value) == PI5_REPLY_INVALID);
    assert(!alarm_enabled && !alarm_pending && value == now + 90);
    assert(mailbox.trace.readback_mismatch && mailbox.trace.property == PI5_RTC_ALARM_ENABLE);
    assert(!mailbox.trace.set && mailbox.trace.expected == 1 && !mailbox.trace.value);
    mode = ENABLE_TIMEOUT;
    assert(pi5_rtc_arm_alarm(&mailbox, &io, 0x1000, 4, 60, true, &value) == PI5_REPLY_TIMEOUT);
    assert(mailbox.blocked && alarm_enabled && value == now + 90);
    unsigned before = writes;
    assert(pi5_rtc_disable_alarm(&mailbox, &io, 0x1000, 4) == PI5_REPLY_BLOCKED && writes == before);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    FILE *file = fopen(argv[1], "rb");
    assert(file);
    static unsigned char dtb[128 * 1024];
    size_t bytes = fread(dtb, 1, sizeof(dtb), file);
    assert(bytes > 40 && feof(file) && !ferror(file));
    fclose(file);

    struct pi5_health result = pi5_health_discover(dtb, bytes);
    assert(result.thermal == 0x107d542200ULL && result.mailbox == 0x107c013880ULL && result.rtc && !result.fan_pwm);
    /* Firmware enables these nodes at boot. Hide the disabled status properties
     * without shifting the rest of the pinned fixture. Missing status means enabled. */
    const unsigned char *fan_status, *pwm_status, *pwms;
    uint32_t fan_bytes;
    const char *pwm = "/axi/pcie@1000120000/rp1/pwm@9c000";
    assert(dt_property(dtb, bytes, "/cooling_fan", "status", &fan_status, &fan_bytes) && fan_bytes == 9);
    assert(dt_property(dtb, bytes, pwm, "status", &pwm_status, &fan_bytes) && fan_bytes == 9);
    dtb[fan_status - dtb - 1] ^= 1;
    dtb[pwm_status - dtb - 1] ^= 1;
    assert(pi5_health_discover(dtb, bytes).fan_pwm == 0x1c0009c000ULL);
    assert(dt_property(dtb, bytes, "/cooling_fan", "pwms", &pwms, &fan_bytes) && fan_bytes == 16);
    dtb[pwms - dtb + 7] ^= 1;
    assert(!pi5_health_discover(dtb, bytes).fan_pwm);
    dtb[pwms - dtb + 7] ^= 1;
    dtb[fan_status - dtb - 1] ^= 1;
    dtb[pwm_status - dtb - 1] ^= 1;
    result = pi5_health_discover(dtb, bytes - 1);
    assert(!result.thermal && !result.mailbox && !result.rtc);
    const unsigned char *p;
    uint32_t n;
    assert(dt_property(dtb, bytes, "/soc@107c000000/rpi_rtc", "firmware", &p, &n) && n == 4);
    unsigned char *change = dtb + (p - dtb) + 3;
    *change ^= 1;
    result = pi5_health_discover(dtb, bytes);
    assert(result.thermal && result.mailbox && !result.rtc);
    *change ^= 1;
    assert(dt_property(dtb, bytes, "/soc@107c000000/avs-monitor@7d542000", "status", &p, &n) && n == 5);
    memcpy(dtb + (p - dtb), "fail", 5);
    result = pi5_health_discover(dtb, bytes);
    assert(!result.thermal && result.mailbox && result.rtc);
    assert(dt_property(dtb, bytes, "/soc@107c000000", "ranges", &p, &n) && n == 16);
    dtb[p - dtb + 7] ^= 1;
    result = pi5_health_discover(dtb, bytes);
    assert(!result.thermal && !result.mailbox && !result.rtc);

    int32_t temperature = 0;
    assert(!pi5_temperature(720, &temperature) && !temperature);
    assert(pi5_temperature((1u << 16) | 721, &temperature) && temperature == 53450);
    assert(pi5_temperature((1u << 10) | 840, &temperature) && temperature == -12000);
    assert(pi5_fan_level(0, true, 49999) == 0 && pi5_fan_level(0, true, 50000) == 1);
    assert(pi5_fan_level(1, true, 67499) == 2 && pi5_fan_level(2, true, 67500) == 3);
    assert(pi5_fan_level(3, true, 75000) == 4 && pi5_fan_level(4, true, 70000) == 4);
    assert(pi5_fan_level(4, true, 69999) == 3 && pi5_fan_level(1, true, 45000) == 1);
    assert(pi5_fan_level(1, true, 44999) == 0 && pi5_fan_level(0, false, 0) == 4);
    assert(
        pi5_fan_percent(0) == 0 && pi5_fan_percent(1) == 30 && pi5_fan_percent(2) == 50 && pi5_fan_percent(3) == 70 &&
        pi5_fan_percent(4) == 100);
    mailbox_test();
    clock_test();
    alarm_test();
    mailbox.blocked = false;
    pending = false;
    mode = SET_ACK;
    assert(pi5_tryboot_arm(&mailbox, &io, 0x1000, 4) == PI5_REPLY_OK && reboot_flags == 0x11);
    reboot_flags = 0x10;
    mode = SET_NO_EFFECT;
    assert(pi5_tryboot_arm(&mailbox, &io, 0x1000, 4) == PI5_REPLY_INVALID && mailbox.trace.readback_mismatch);
    mode = UNSUPPORTED;
    assert(pi5_tryboot_arm(&mailbox, &io, 0x1000, 4) == PI5_REPLY_REJECTED && reboot_flags == 0x10);
    unsigned char edid[128] = {0};
    mode = VALID;
    assert(pi5_edid_read(&mailbox, &io, 0x1000, 4, 0, edid) == PI5_REPLY_OK && edid[0] == 0x11 && edid[3] == 0x44);
    mode = BAD_LENGTH;
    assert(pi5_edid_read(&mailbox, &io, 0x1000, 4, 1, edid) == PI5_REPLY_INVALID);
    mode = NO_REPLY;
    assert(pi5_edid_read(&mailbox, &io, 0x1000, 4, 0, edid) == PI5_REPLY_TIMEOUT && mailbox.blocked);
    puts("PASS: Pi 5 health DT wiring, thermal conversion, mailbox reply validation and bounded recovery.");
    puts("PASS: fan thresholds, falling hysteresis, duty curve and full cooling on an invalid sample.");
    puts("PASS: RTC SET readback, short alarm replies, date/enable validation, stale reads and timeout retention.");
    puts("PASS: relative alarm with unset UTC, absolute guard, pending readback, disable and failure recovery.");
    puts("PASS: empty and short RTC SET responses, rejection of wrong selectors, and independent register readback.");
    puts("PASS: mailbox tryboot preserves existing reboot flags and requires readback.");
    return 0;
}
