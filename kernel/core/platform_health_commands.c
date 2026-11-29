#include "console.h"
#include "cpu.h"
#include "irq.h"
#include "mmu.h"
#include "network_worker.h"
#include "platform_health.h"
#include "process.h"
#include "trust_time.h"

static _Alignas(16) volatile uint32_t message[PI5_MESSAGE_WORDS];
static struct pi5_mailbox mailbox={.message=message};

static bool equal(const char *a, const char *b)
{
    while (*a && *a==*b) { ++a; ++b; }
    return *a==*b;
}

static uint32_t read_register(uintptr_t base, unsigned offset)
{
    return *(volatile uint32_t *)(base+offset);
}

static void write_register(uintptr_t base, unsigned offset, uint32_t value)
{
    *(volatile uint32_t *)(base+offset)=value;
}

static void sync_io(void)
{
    __asm__ volatile("dsb sy" ::: "memory");
}

static void show_source(const char *name, uintptr_t address)
{
    console_write(name);
    if (address) { console_hex(address); }
    else { console_write("unavailable"); }
    console_write("\n");
}

static void show_temperature(uintptr_t address)
{
    int32_t temperature;
    if (!address || !pi5_temperature(read_register(address,0),&temperature)) {
        console_write("SoC temperature: unavailable (sensor absent or sample invalid).\n");
        return;
    }
    console_write("SoC temperature_mC=");
    if (temperature<0) { console_write("-"); temperature=-temperature; }
    console_u64((uint32_t)temperature);
    console_write("\n");
}

static bool prefix(const char *text,const char *name)
{
    while (*name) { if (*text++!=*name++) { return false; } }
    return true;
}

enum rtc_operation { RTC_READ, RTC_SET_CLOCK, RTC_ARM, RTC_ARM_REL, RTC_DISABLE };

static bool firmware_property(uintptr_t base,enum pi5_property property,enum rtc_operation operation,
                              uint32_t seconds,uint32_t *value)
{
    if (!base) { console_write("Firmware query: unavailable (device-tree resource absent).\n"); return false; }
    uintptr_t address=(uintptr_t)message;
    if (address>0x40000000-sizeof(message) || !mmu_dma_buffer(address,sizeof(message))) {
        console_write("Firmware query: DMA buffer unavailable.\n");
        return false;
    }
    /* Raspberry Pi firmware's uncached VideoCore alias for low RAM. */
    mailbox.bus_address=(uint32_t)address|0xc0000000;
    static const struct pi5_mailbox_io io={read_register,write_register,timer_ticks,sync_io};
    uint64_t timeout=timer_frequency()/2;
    enum pi5_reply reply;
    switch (operation) {
    case RTC_SET_CLOCK: reply=pi5_rtc_set_time(&mailbox,&io,base,timeout,seconds,value); break;
    case RTC_ARM: case RTC_ARM_REL:
        reply=pi5_rtc_arm_alarm(&mailbox,&io,base,timeout,seconds,operation==RTC_ARM_REL,value); break;
    case RTC_DISABLE: reply=pi5_rtc_disable_alarm(&mailbox,&io,base,timeout); break;
    default: reply=pi5_property_read(&mailbox,&io,base,timeout,property,value); break;
    }
    if (reply!=PI5_REPLY_OK) {
        static const char *const failure[]={
            [PI5_REPLY_BUSY]="mailbox busy",
            [PI5_REPLY_TIMEOUT]="timed out; disabled until reboot",
            [PI5_REPLY_MISMATCH]="unexpected response; disabled until reboot",
            [PI5_REPLY_REJECTED]="tag refused or unsupported",
            [PI5_REPLY_INVALID]="invalid request or response",
            [PI5_REPLY_BLOCKED]="disabled until reboot",
            [PI5_REPLY_ALARM_ACTIVE]="an alarm is already enabled; use rtcalarm off to replace it",
            [PI5_REPLY_ALARM_TIME]="deadline must be in the future and within the RTC range. Absolute alarms require a set RTC clock"
        };
        console_write(operation==RTC_READ ? "Firmware query: " :
                      operation==RTC_SET_CLOCK ? "RTC set unverified: " : "RTC alarm change unverified: ");
        console_write(failure[reply]); console_write(".\n");
        const struct pi5_mailbox_trace *trace=&mailbox.trace;
        if ((reply==PI5_REPLY_INVALID || reply==PI5_REPLY_REJECTED) && trace->received) {
            console_write(trace->set ? "Mailbox SET" : "Mailbox GET");
            if (trace->property!=PI5_THROTTLED) {
                console_write(" RTC register=");console_u64(trace->property-PI5_RTC_TIME);
            }
            console_write(" status=");console_hex(trace->status);
            console_write(" tag_status=");console_hex(trace->tag_status);
            console_write(" selector=");console_hex(trace->selector);
            console_write(" value=");console_hex(trace->value);
            if (trace->set || trace->readback_mismatch) {
                console_write(" expected=");console_hex(trace->expected);
            }
            console_write("\n");
        }
        return false;
    }
    return true;
}

static void show_power(uint32_t flags)
{
    static const char *const names[]={" undervoltage"," frequency_capped"," throttled"," soft_limit"};
    console_write("Firmware throttle_flags="); console_hex(flags);
    for (unsigned i=0;i<4;++i) {
        console_write(names[i]); console_write(flags&(1u<<i) ? "_now=yes" : "_now=no");
        console_write(names[i]); console_write(flags&(1u<<(i+16)) ? "_seen=yes" : "_seen=no");
    }
    console_write("\n");
}

static void show_rtc(const char *label,uint32_t value)
{
    char date[UTC_TEXT_BYTES];
    (void)utc_format(value,date);
    console_write(label); console_u64(value); console_write(" "); console_write(date);
    console_write("\n");
}

uintptr_t platform_rtc_wake_arm(const void *dtb,uint32_t seconds)
{
    struct pi5_health resources=pi5_health_discover(dtb,0x200000);
    uintptr_t base=resources.rtc ? resources.mailbox : 0;
    uint32_t target;
    if (!firmware_property(base,PI5_RTC_ALARM,RTC_ARM_REL,seconds,&target)) { return 0; }
    show_rtc("RTC wake armed and verified unix_seconds=",target);
    return base;
}

bool platform_rtc_wake_cancel(uintptr_t base)
{
    return firmware_property(base,PI5_RTC_ALARM_ENABLE,RTC_DISABLE,0,NULL);
}

static bool parse_seconds(const char *text,uint64_t *value)
{
    uint64_t n=0;
    for (;*text>='0' && *text<='9';++text) {
        n=n*10+(unsigned)(*text-'0');
        if (n>UINT32_MAX) { return false; }
    }
    *value=n;
    return !*text && n;
}

static void rtc_alarm_wait(uintptr_t base,uint64_t seconds)
{
    uint64_t hz=timer_frequency();
    if (hz<10 || hz>UINT64_MAX/seconds || !irq_timer_running()) {
        console_write("RTC alarm wait requires a working timer.\n");
        return;
    }
    uint32_t pending,enabled,target;
    if (!firmware_property(base,PI5_RTC_ALARM_ENABLE,RTC_READ,0,&enabled)) { return; }
    if (!firmware_property(base,PI5_RTC_ALARM_PENDING,RTC_READ,0,&pending)) { return; }
    if (pending) { console_write("RTC alarm pending=yes\n");return; }
    if (!enabled) { console_write("RTC alarm wait: no alarm enabled.\n");return; }
    if (!firmware_property(base,PI5_RTC_ALARM,RTC_READ,0,&target)) { return; }

    console_write("Waiting for the RTC alarm. Ctrl+C returns to the monitor.\n");
    uint64_t start=timer_ticks(),last=start;
    while (irq_timer_running()) {
        if (console_getc()==3) { console_write("RTC alarm wait interrupted.\n");return; }
        uint64_t now=timer_ticks();
        if (now-last>=hz/10 || now-start>=hz*seconds) {
            if (!firmware_property(base,PI5_RTC_ALARM_PENDING,RTC_READ,0,&pending)) { return; }
            if (pending) { console_write("RTC alarm pending=yes\n");return; }
            if (now-start>=hz*seconds) {
                uint32_t rtc_now;
                if (firmware_property(base,PI5_RTC_TIME,RTC_READ,0,&rtc_now)) {
                    console_write(rtc_now>=target ? "RTC alarm time reached, pending flag still clear." :
                                                   "RTC alarm wait timed out before the alarm time.");
                    console_write(" rtc=");console_u64(rtc_now);
                    console_write(" alarm=");console_u64(target);console_write("\n");
                }
                return;
            }
            last=now;
        }
        irq_run_deferred();
        network_worker_service();
        process_service_step();
        if (irq_timer_running()) { __asm__ volatile("wfi" ::: "memory"); }
    }
    console_write("RTC alarm wait stopped because the timer stopped.\n");
}

static void rtc_alarm_command(uintptr_t base,const char *line)
{
    uint32_t value,enabled;
    if (!*line) {
        if (!firmware_property(base,PI5_RTC_ALARM_ENABLE,RTC_READ,0,&enabled)) { return; }
        if (firmware_property(base,PI5_RTC_ALARM,RTC_READ,0,&value)) {
            show_rtc(enabled ? "RTC alarm enabled unix_seconds=" : "RTC alarm disabled unix_seconds=",value);
        } else {
            console_write(enabled ? "RTC alarm enabled, timestamp unavailable.\n" :
                                    "RTC alarm disabled, timestamp unavailable.\n");
        }
        if (firmware_property(base,PI5_RTC_ALARM_PENDING,RTC_READ,0,&value)) {
            console_write(value ? "RTC alarm pending=yes\n" : "RTC alarm pending=no\n");
        }
        return;
    }
    if (equal(line," wait") || prefix(line," wait ")) {
        uint64_t seconds=30;
        if (line[5] && (!parse_seconds(line+6,&seconds) || seconds>300)) {
            console_write("Usage: rtcalarm wait [1..300]\n");
        } else { rtc_alarm_wait(base,seconds); }
        return;
    }
    if (equal(line," off")) {
        if (firmware_property(base,PI5_RTC_ALARM_ENABLE,RTC_DISABLE,0,NULL)) {
            console_write("RTC alarm disabled and pending cleared.\n");
        }
        return;
    }
    uint64_t seconds;
    bool relative=prefix(line," +");
    if (!(relative ? parse_seconds(line+2,&seconds) :
          prefix(line," set ") && utc_parse(line+5,&seconds) && seconds>=UTC_FIRST_SET && seconds<=UINT32_MAX)) {
        console_write("Usage: rtcalarm [off | wait [SECONDS] | +SECONDS | set YYYY-MM-DDTHH:MM:SSZ]\n");
        return;
    }
    if (firmware_property(base,PI5_RTC_ALARM,relative ? RTC_ARM_REL : RTC_ARM,(uint32_t)seconds,&value)) {
        show_rtc("RTC alarm armed and verified unix_seconds=",value);
    }
}

bool platform_health_command(const char *line, const void *dtb, bool pi5)
{
    bool inventory=equal(line,"platforminfo");
    bool thermal=equal(line,"therminfo");
    bool power=equal(line,"powerinfo");
    bool rtc=equal(line,"rtcinfo"),sync=equal(line,"rtcsync");
    bool alarm=equal(line,"rtcalarm") || prefix(line,"rtcalarm ");
    bool set=equal(line,"rtcset") || prefix(line,"rtcset ");
    if (!inventory && !thermal && !power && !rtc && !sync && !alarm && !set) { return false; }
    if (!pi5) { console_write("Platform health: requires Raspberry Pi 5.\n"); return true; }

    struct pi5_health resources=pi5_health_discover(dtb,0x200000);
    if (inventory) {
        show_source("Pi 5 AVS thermal register: ",resources.thermal);
        show_source("Pi 5 firmware mailbox: ",resources.mailbox);
        console_write(resources.rtc ? "Pi 5 RTC: described by device tree.\n" : "Pi 5 RTC: unavailable.\n");
    } else if (thermal) {
        show_temperature(resources.thermal);
    } else if (alarm) {
        rtc_alarm_command(resources.rtc ? resources.mailbox : 0,line+8);
    } else {
        uintptr_t base=power || resources.rtc ? resources.mailbox : 0;
        enum pi5_property property=power ? PI5_THROTTLED : PI5_RTC_TIME;
        uint32_t value;
        uint64_t seconds=0;
        const char *date=set ? (line[6] ? line+7 : "") : NULL;
        if (date && (!utc_parse(date,&seconds) || seconds<UTC_FIRST_SET || seconds>UINT32_MAX)) {
            console_write("Usage: rtcset <YYYY-MM-DDTHH:MM:SSZ> (2000 through 2106-02-07T06:28:15Z).\n");
            return true;
        }
        if (!firmware_property(base,property,set ? RTC_SET_CLOCK : RTC_READ,(uint32_t)seconds,&value)) { return true; }
        if (power) { show_power(value); }
        else if (sync) {
            if (value<UTC_FIRST_SET) { console_write("RTC time must be set before UTC sync.\n"); }
            else { (void)system_utc_set(value,true); }
        } else {
            show_rtc(set ? "RTC set verified unix_seconds=" : "RTC unix_seconds=",value);
            if (value<UTC_FIRST_SET) {
                console_write("RTC UTC unset. Relative alarms can use the running RTC counter.\n");
            }
        }
    }
    return true;
}
