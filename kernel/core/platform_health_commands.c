#include "console.h"
#include "cpu.h"
#include "irq.h"
#include "irq_probe.h"
#include "mmu.h"
#include "network_worker.h"
#include "platform_health.h"
#include "process.h"
#include "trust_time.h"
#include "media.h"
#ifdef OUROS_PI5
#include "exception.h"
#include "resources.h"
#include "rp1_probe.h"
#endif

static _Alignas(16) volatile uint32_t message[PI5_MESSAGE_WORDS];
static struct pi5_mailbox mailbox = {.message = message};

static bool equal(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

static uint32_t read_register(uintptr_t base, unsigned offset) { return *(volatile uint32_t *)(base + offset); }

static void write_register(uintptr_t base, unsigned offset, uint32_t value)
{ *(volatile uint32_t *)(base + offset) = value; }

static void sync_io(void) { __asm__ volatile("dsb sy" ::: "memory"); }

static const struct pi5_mailbox_io mailbox_io = {read_register, write_register, timer_ticks, sync_io};

static bool prepare_mailbox(void)
{
    uintptr_t address = (uintptr_t)message;
    if (address > 0x40000000 - sizeof(message) || !mmu_dma_buffer(address, sizeof(message))) { return false; }
    /* Raspberry Pi firmware's uncached VideoCore alias for low RAM. */
    mailbox.bus_address = (uint32_t)address | 0xc0000000;
    return true;
}

static void hdmi_inventory(const void *dtb, bool audio)
{
    uintptr_t base = pi5_health_discover(dtb, 0x200000).mailbox;
    static unsigned char blocks[128 * HDMI_EDID_MAX_BLOCKS];
    if (!base || !prepare_mailbox() ||
        pi5_edid_read(&mailbox, &mailbox_io, base, timer_frequency() / 2, 0, blocks) != PI5_REPLY_OK) {
        console_write("HDMI EDID unavailable.\n");
        return;
    }
    unsigned count = 1u + blocks[126];
    if (count > HDMI_EDID_MAX_BLOCKS) {
        console_write("HDMI EDID extension limit exceeded.\n");
        return;
    }
    for (unsigned i = 1; i < count; ++i) {
        if (pi5_edid_read(&mailbox, &mailbox_io, base, timer_frequency() / 2, i, blocks + 128 * i) != PI5_REPLY_OK) {
            console_write("HDMI EDID extension unavailable.\n");
            return;
        }
    }
    struct hdmi_edid_info info;
    if (!media_edid_parse(blocks, 128u * count, &info)) {
        console_write("HDMI EDID invalid.\n");
        return;
    }
    if (audio) {
        console_write("HDMI sink stereo PCM 48kHz/16-bit=");
        console_write(info.pcm_stereo_48k16 ? "yes\n" : "no\n");
        console_write("HDMI playback controller unavailable.\n");
        return;
    }
    console_write("HDMI advertised progressive modes (up to 1080p):\n");
    for (unsigned i = 0; i < info.count; ++i) {
        const struct hdmi_edid_mode *mode = &info.modes[i];
        console_u64(mode->width);
        console_putc('x');
        console_u64(mode->height);
        console_putc('@');
        console_u64(mode->refresh_hz);
        console_write(" Hz\n");
    }
}

bool platform_tryboot_request(const void *dtb)
{
    uintptr_t base = pi5_health_discover(dtb, 0x200000).mailbox;
    return base && prepare_mailbox() &&
        pi5_tryboot_arm(&mailbox, &mailbox_io, base, timer_frequency() / 2) == PI5_REPLY_OK;
}

static void show_source(const char *name, uintptr_t address)
{
    console_write(name);
    if (address) {
        console_hex(address);
    } else {
        console_write("unavailable");
    }
    console_write("\n");
}

static void show_temperature(uintptr_t address)
{
    int32_t temperature;
    if (!address || !pi5_temperature(read_register(address, 0), &temperature)) {
        console_write("SoC temperature: unavailable (sensor absent or sample invalid).\n");
        return;
    }
    console_write("SoC temperature_mC=");
    if (temperature < 0) {
        console_write("-");
        temperature = -temperature;
    }
    console_u64((uint32_t)temperature);
    console_write("\n");
}

static bool prefix(const char *text, const char *name)
{
    while (*name) {
        if (*text++ != *name++) { return false; }
    }
    return true;
}

enum rtc_operation { RTC_READ, RTC_SET_CLOCK, RTC_ARM, RTC_ARM_REL, RTC_DISABLE };

static bool firmware_property(
    uintptr_t base, enum pi5_property property, enum rtc_operation operation, uint32_t seconds, uint32_t *value)
{
    if (!base) {
        console_write("Firmware query: unavailable (device-tree resource absent).\n");
        return false;
    }
    if (!prepare_mailbox()) {
        console_write("Firmware query: DMA buffer unavailable.\n");
        return false;
    }
    uint64_t timeout = timer_frequency() / 2;
    enum pi5_reply reply;
    switch (operation) {
        case RTC_SET_CLOCK: reply = pi5_rtc_set_time(&mailbox, &mailbox_io, base, timeout, seconds, value); break;
        case RTC_ARM:
        case RTC_ARM_REL:
            reply = pi5_rtc_arm_alarm(&mailbox, &mailbox_io, base, timeout, seconds, operation == RTC_ARM_REL, value);
            break;
        case RTC_DISABLE: reply = pi5_rtc_disable_alarm(&mailbox, &mailbox_io, base, timeout); break;
        default: reply = pi5_property_read(&mailbox, &mailbox_io, base, timeout, property, value); break;
    }
    if (reply != PI5_REPLY_OK) {
        static const char *const failure[] = {
            [PI5_REPLY_BUSY] = "mailbox busy",
            [PI5_REPLY_TIMEOUT] = "timed out; disabled until reboot",
            [PI5_REPLY_MISMATCH] = "unexpected response; disabled until reboot",
            [PI5_REPLY_REJECTED] = "tag refused or unsupported",
            [PI5_REPLY_INVALID] = "invalid request or response",
            [PI5_REPLY_BLOCKED] = "disabled until reboot",
            [PI5_REPLY_ALARM_ACTIVE] = "an alarm is already enabled; use rtcalarm off to replace it",
            [PI5_REPLY_ALARM_TIME] =
                "deadline must be in the future and within the RTC range. Absolute alarms require a set RTC clock"};
        console_write(
            operation == RTC_READ            ? "Firmware query: "
                : operation == RTC_SET_CLOCK ? "RTC set unverified: "
                                             : "RTC alarm change unverified: ");
        console_write(failure[reply]);
        console_write(".\n");
        const struct pi5_mailbox_trace *trace = &mailbox.trace;
        if ((reply == PI5_REPLY_INVALID || reply == PI5_REPLY_REJECTED) && trace->received) {
            console_write(trace->set ? "Mailbox SET" : "Mailbox GET");
            if (trace->property != PI5_THROTTLED) {
                console_write(" RTC register=");
                console_u64(trace->property - PI5_RTC_TIME);
            }
            console_write(" status=");
            console_hex(trace->status);
            console_write(" tag_status=");
            console_hex(trace->tag_status);
            console_write(" selector=");
            console_hex(trace->selector);
            console_write(" value=");
            console_hex(trace->value);
            if (trace->set || trace->readback_mismatch) {
                console_write(" expected=");
                console_hex(trace->expected);
            }
            console_write("\n");
        }
        return false;
    }
    return true;
}

static void show_power(uint32_t flags)
{
    static const char *const names[] = {" undervoltage", " frequency_capped", " throttled", " soft_limit"};
    console_write("Firmware throttle_flags=");
    console_hex(flags);
    for (unsigned i = 0; i < 4; ++i) {
        console_write(names[i]);
        console_write(flags & (1u << i) ? "_now=yes" : "_now=no");
        console_write(names[i]);
        console_write(flags & (1u << (i + 16)) ? "_seen=yes" : "_seen=no");
    }
    console_write("\n");
}

#ifdef OUROS_PI5
enum {
    FAN_GPIO = 45,
    FAN_GPIO_CTRL = 0xd8000 + (FAN_GPIO - 34) * 8 + 4,
    PWM_GLOBAL = 0,
    PWM_CONTROL = 0x44,
    PWM_RANGE = 0x48,
    PWM_DUTY = 0x50
};
static struct pi5_health health;
static struct {
    uint64_t temperature_at, power_at;
    unsigned ticket, level;
    uint32_t range, original_duty, last_duty, power_flags;
    bool valid_temperature, thermal_warning, faulted;
    int32_t temperature;
} governor;

static bool bridge_read(void *context, uint32_t offset, uint32_t *value)
{ return exception_mmio_read32((uintptr_t)context + offset, value); }

static bool fan_registers(uint32_t *range, uint32_t *duty)
{
    if (!health.fan_pwm || !mmu_enabled()) { return false; }
    struct xhci_observer bridge = {.context = (void *)(uintptr_t)RP1_PCIE_BASE, .span = 0x10000, .read32 = bridge_read};
    uint32_t gpio, global, control;
    return rp1_reachable(&bridge, FAN_GPIO_CTRL + 3) == RP1_SNAPSHOT_OK &&
        exception_mmio_read32(RP1_LIVE_BASE + FAN_GPIO_CTRL, &gpio) && !(gpio & 0x3f01f) &&
        exception_mmio_read32(health.fan_pwm + PWM_GLOBAL, &global) && (global & (1u << 3)) &&
        exception_mmio_read32(health.fan_pwm + PWM_CONTROL, &control) && (control & 0x7f) == 9 &&
        exception_mmio_read32(health.fan_pwm + PWM_RANGE, range) && *range && *range <= 0x10000 &&
        exception_mmio_read32(health.fan_pwm + PWM_DUTY, duty) && *duty <= *range;
}

static bool fan_write(uint32_t duty)
{
    uint32_t range, current, actual;
    if (!fan_registers(&range, &current) || range != governor.range || current != governor.last_duty) { return false; }
    if (current == duty) { return true; }
    bool ok = exception_mmio_write32(health.fan_pwm + PWM_DUTY, duty);
    sync_io();
    if (!ok || !exception_mmio_read32(health.fan_pwm + PWM_DUTY, &actual) || actual != duty) { return false; }
    governor.last_duty = duty;
    return true;
}

static void fan_command(const char *line)
{
    if (equal(line, "fanauto on") && !governor.ticket) {
        const struct resource_range claims[] = {
            {RESOURCE_MMIO, 0, health.fan_pwm, 0x100}, {RESOURCE_GPIO, RP1_GPIO_BASE, FAN_GPIO, 1}};
        uint32_t range, duty;
        if (!fan_registers(&range, &duty) || !(governor.ticket = resource_acquire("pi5-fan", claims, 2))) {
            console_write("Fan control requires an enabled fan node, a live firmware PWM channel and free claims.\n");
            return;
        }
        governor.range = range;
        governor.original_duty = governor.last_duty = duty;
        governor.faulted = false;
        governor.level = 0;
        governor.temperature_at = 0;
        platform_health_service(false);
    } else if (equal(line, "fanauto off") && governor.ticket) {
        if (!fan_write(governor.original_duty) || !resource_release(governor.ticket)) {
            governor.faulted = true;
            console_write("Fan duty restoration unverified; claims retained.\n");
            return;
        }
        governor.ticket = 0;
        governor.faulted = false;
    }
    console_write("Fan auto=");
    console_write(governor.faulted ? "fault" : governor.ticket ? "on" : "off");
    if (governor.ticket && !governor.faulted) {
        console_write(" duty_percent=");
        console_u64(pi5_fan_percent(governor.level));
    }
    console_write(health.fan_pwm ? " device-tree=enabled\n" : " device-tree=unavailable\n");
}
#endif

void platform_health_init(const void *dtb)
{
#ifdef OUROS_PI5
    health = pi5_health_discover(dtb, 0x200000);
#else
    (void)dtb;
#endif
}

void platform_health_service(bool power_poll)
{
#ifdef OUROS_PI5
    if (!mmu_enabled()) { return; }
    uint64_t now = timer_ticks(), hz = timer_frequency();
    if (health.thermal && now >= governor.temperature_at) {
        governor.temperature_at = now + hz;
        uint32_t raw;
        governor.valid_temperature = exception_mmio_read32(health.thermal, &raw) &&
            pi5_temperature(raw, &governor.temperature) && governor.temperature >= -40000 &&
            governor.temperature <= 125000;
        unsigned level = pi5_fan_level(governor.level, governor.valid_temperature, governor.temperature);
        if (governor.valid_temperature && governor.temperature >= 75000 && !governor.thermal_warning) {
            governor.thermal_warning = true;
            console_write("Thermal warning: SoC at or above 75 C.\n");
        } else if (governor.valid_temperature && governor.temperature < 70000) {
            governor.thermal_warning = false;
        }
        if (governor.ticket && !governor.faulted && !fan_write((governor.range * pi5_fan_percent(level) + 50) / 100)) {
            governor.faulted = true;
            console_write("Fan PWM readback failed; automatic control suspended.\n");
        }
        governor.level = level;
    }
    /* Firmware mailbox requests can block. Sample power only at an idle console. */
    if (power_poll && health.mailbox && now >= governor.power_at && !mailbox.blocked && prepare_mailbox()) {
        governor.power_at = now + 5 * hz;
        uint32_t flags;
        if (pi5_property_read(&mailbox, &mailbox_io, health.mailbox, hz / 10, PI5_THROTTLED, &flags) == PI5_REPLY_OK &&
            (flags & 15u) != governor.power_flags) {
            governor.power_flags = flags & 15u;
            show_power(flags);
        }
    }
#else
    (void)power_poll;
#endif
}

bool platform_rtc_sample(const char *board, const void *dtb, uint64_t *seconds)
{
    if (!dtb || !seconds) { return false; }
#ifdef OUROS_PI5
    (void)board;
    struct pi5_health resources = pi5_health_discover(dtb, 0x200000);
    uint32_t value;
    if (!resources.rtc || !firmware_property(resources.mailbox, PI5_RTC_TIME, RTC_READ, 0, &value)) { return false; }
    *seconds = value;
#else
    struct irq_probe probe;
    if (!irq_probe_discover(board, dtb, 0x200000, &probe) || probe.kind != IRQ_PROBE_PL031) { return false; }
    *seconds = read_register(probe.base, 0);
#endif
    return *seconds >= UTC_FIRST_SET;
}

static void show_rtc(const char *label, uint32_t value)
{
    char date[UTC_TEXT_BYTES];
    (void)utc_format(value, date);
    console_write(label);
    console_u64(value);
    console_write(" ");
    console_write(date);
    console_write("\n");
}

uintptr_t platform_rtc_wake_arm(const void *dtb, uint32_t seconds)
{
    struct pi5_health resources = pi5_health_discover(dtb, 0x200000);
    uintptr_t base = resources.rtc ? resources.mailbox : 0;
    uint32_t target;
    if (!firmware_property(base, PI5_RTC_ALARM, RTC_ARM_REL, seconds, &target)) { return 0; }
    show_rtc("RTC wake armed and verified unix_seconds=", target);
    return base;
}

bool platform_rtc_wake_cancel(uintptr_t base)
{ return firmware_property(base, PI5_RTC_ALARM_ENABLE, RTC_DISABLE, 0, NULL); }

static bool parse_seconds(const char *text, uint64_t *value)
{
    uint64_t n = 0;
    for (; *text >= '0' && *text <= '9'; ++text) {
        n = n * 10 + (unsigned)(*text - '0');
        if (n > UINT32_MAX) { return false; }
    }
    *value = n;
    return !*text && n;
}

static void rtc_alarm_wait(uintptr_t base, uint64_t seconds)
{
    uint64_t hz = timer_frequency();
    if (hz < 10 || hz > UINT64_MAX / seconds || !irq_timer_running()) {
        console_write("RTC alarm wait requires a working timer.\n");
        return;
    }
    uint32_t pending, enabled, target;
    if (!firmware_property(base, PI5_RTC_ALARM_ENABLE, RTC_READ, 0, &enabled)) { return; }
    if (!firmware_property(base, PI5_RTC_ALARM_PENDING, RTC_READ, 0, &pending)) { return; }
    if (pending) {
        console_write("RTC alarm pending=yes\n");
        return;
    }
    if (!enabled) {
        console_write("RTC alarm wait: no alarm enabled.\n");
        return;
    }
    if (!firmware_property(base, PI5_RTC_ALARM, RTC_READ, 0, &target)) { return; }

    console_write("Waiting for the RTC alarm. Ctrl+C returns to the monitor.\n");
    uint64_t start = timer_ticks(), last = start;
    while (irq_timer_running()) {
        if (console_getc() == 3) {
            console_write("RTC alarm wait interrupted.\n");
            return;
        }
        uint64_t now = timer_ticks();
        if (now - last >= hz / 10 || now - start >= hz * seconds) {
            if (!firmware_property(base, PI5_RTC_ALARM_PENDING, RTC_READ, 0, &pending)) { return; }
            if (pending) {
                console_write("RTC alarm pending=yes\n");
                return;
            }
            if (now - start >= hz * seconds) {
                uint32_t rtc_now;
                if (firmware_property(base, PI5_RTC_TIME, RTC_READ, 0, &rtc_now)) {
                    console_write(
                        rtc_now >= target ? "RTC alarm time reached, pending flag still clear."
                                          : "RTC alarm wait timed out before the alarm time.");
                    console_write(" rtc=");
                    console_u64(rtc_now);
                    console_write(" alarm=");
                    console_u64(target);
                    console_write("\n");
                }
                return;
            }
            last = now;
        }
        irq_run_deferred();
        network_worker_service();
        process_service_step();
        if (irq_timer_running()) { __asm__ volatile("wfi" ::: "memory"); }
    }
    console_write("RTC alarm wait stopped because the timer stopped.\n");
}

static void rtc_alarm_command(uintptr_t base, const char *line)
{
    uint32_t value, enabled;
    if (!*line) {
        if (!firmware_property(base, PI5_RTC_ALARM_ENABLE, RTC_READ, 0, &enabled)) { return; }
        if (firmware_property(base, PI5_RTC_ALARM, RTC_READ, 0, &value)) {
            show_rtc(enabled ? "RTC alarm enabled unix_seconds=" : "RTC alarm disabled unix_seconds=", value);
        } else {
            console_write(
                enabled ? "RTC alarm enabled, timestamp unavailable.\n"
                        : "RTC alarm disabled, timestamp unavailable.\n");
        }
        if (firmware_property(base, PI5_RTC_ALARM_PENDING, RTC_READ, 0, &value)) {
            console_write(value ? "RTC alarm pending=yes\n" : "RTC alarm pending=no\n");
        }
        return;
    }
    if (equal(line, " wait") || prefix(line, " wait ")) {
        uint64_t seconds = 30;
        if (line[5] && (!parse_seconds(line + 6, &seconds) || seconds > 300)) {
            console_write("Usage: rtcalarm wait [1..300]\n");
        } else {
            rtc_alarm_wait(base, seconds);
        }
        return;
    }
    if (equal(line, " off")) {
        if (firmware_property(base, PI5_RTC_ALARM_ENABLE, RTC_DISABLE, 0, NULL)) {
            console_write("RTC alarm disabled and pending cleared.\n");
        }
        return;
    }
    uint64_t seconds;
    bool relative = prefix(line, " +");
    if (!(relative ? parse_seconds(line + 2, &seconds)
                   : prefix(line, " set ") && utc_parse(line + 5, &seconds) && seconds >= UTC_FIRST_SET &&
                  seconds <= UINT32_MAX)) {
        console_write("Usage: rtcalarm [off | wait [SECONDS] | +SECONDS | set YYYY-MM-DDTHH:MM:SSZ]\n");
        return;
    }
    if (firmware_property(base, PI5_RTC_ALARM, relative ? RTC_ARM_REL : RTC_ARM, (uint32_t)seconds, &value)) {
        show_rtc("RTC alarm armed and verified unix_seconds=", value);
    }
}

bool platform_health_command(const char *line, const void *dtb, bool pi5)
{
    if (equal(line, "hdmiaudio pcmtest")) {
        static int16_t samples[2 * HDMI_PCM_BLOCK_FRAMES];
        static uint32_t words[2 * HDMI_PCM_BLOCK_FRAMES];
        media_pcm_generate_tone(samples, HDMI_PCM_BLOCK_FRAMES, MEDIA_AUDIO_RATE, 1000, 12000);
        if (media_hdmi_pcm_block(samples, HDMI_PCM_BLOCK_FRAMES, 50, words, 2 * HDMI_PCM_BLOCK_FRAMES)) {
            console_write("HDMI PCM formatted block hash=");
            console_hex(media_frame_fnv1a(words, 2 * HDMI_PCM_BLOCK_FRAMES));
            console_write(" (192 stereo frames, 48kHz, 16-bit, volume=50%; no device output)\n");
        }
        return true;
    }
    if (equal(line, "hdmimodes") || equal(line, "hdmiaudio info")) {
        if (pi5) {
            hdmi_inventory(dtb, equal(line, "hdmiaudio info"));
        } else {
            console_write("HDMI firmware inventory requires Raspberry Pi 5.\n");
        }
        return true;
    }
    bool inventory = equal(line, "platforminfo");
    bool thermal = equal(line, "therminfo");
    bool power = equal(line, "powerinfo");
    bool fan = equal(line, "faninfo") || equal(line, "fanauto on") || equal(line, "fanauto off");
    bool rtc = equal(line, "rtcinfo"), sync = equal(line, "rtcsync");
    bool alarm = equal(line, "rtcalarm") || prefix(line, "rtcalarm ");
    bool set = equal(line, "rtcset") || prefix(line, "rtcset ");
    if (!inventory && !thermal && !power && !fan && !rtc && !sync && !alarm && !set) { return false; }
    if (!pi5) {
        console_write("Platform health: requires Raspberry Pi 5.\n");
        return true;
    }
#ifdef OUROS_PI5
    if (fan) {
        fan_command(line);
        return true;
    }
#endif

    struct pi5_health resources = pi5_health_discover(dtb, 0x200000);
    if (inventory) {
        show_source("Pi 5 AVS thermal register: ", resources.thermal);
        show_source("Pi 5 firmware mailbox: ", resources.mailbox);
        show_source("Pi 5 fan PWM: ", resources.fan_pwm);
        console_write(resources.rtc ? "Pi 5 RTC: described by device tree.\n" : "Pi 5 RTC: unavailable.\n");
    } else if (thermal) {
        show_temperature(resources.thermal);
    } else if (alarm) {
        rtc_alarm_command(resources.rtc ? resources.mailbox : 0, line + 8);
    } else {
        uintptr_t base = power || resources.rtc ? resources.mailbox : 0;
        enum pi5_property property = power ? PI5_THROTTLED : PI5_RTC_TIME;
        uint32_t value;
        uint64_t seconds = 0;
        const char *date = set ? (line[6] ? line + 7 : "") : NULL;
        if (date && (!utc_parse(date, &seconds) || seconds < UTC_FIRST_SET || seconds > UINT32_MAX)) {
            console_write("Usage: rtcset <YYYY-MM-DDTHH:MM:SSZ> (2000 through 2106-02-07T06:28:15Z).\n");
            return true;
        }
        if (!firmware_property(base, property, set ? RTC_SET_CLOCK : RTC_READ, (uint32_t)seconds, &value)) {
            return true;
        }
        if (power) {
            show_power(value);
        } else if (sync) {
            if (value < UTC_FIRST_SET) {
                console_write("RTC time must be set before UTC sync.\n");
            } else {
                (void)system_utc_set(value, true);
            }
        } else {
            show_rtc(set ? "RTC set verified unix_seconds=" : "RTC unix_seconds=", value);
            if (value < UTC_FIRST_SET) {
                console_write("RTC UTC unset. Relative alarms can use the running RTC counter.\n");
            }
        }
    }
    return true;
}
