#include "platform_health.h"
#include "trust_time.h"

enum { RX_READ=0x00, RX_STATUS=0x18, TX_WRITE=0x20, TX_STATUS=0x38, PROPERTY_CHANNEL=8 };
#define RX_EMPTY (1u<<30)
#define TX_FULL (1u<<31)
#define RESPONSE_OK (1u<<31)

enum pi5_reply pi5_edid_read(struct pi5_mailbox *mailbox,const struct pi5_mailbox_io *io,
                            uintptr_t base,uint64_t timeout_ticks,unsigned block,unsigned char out[128])
{
    if (!mailbox || !io || !out || !timeout_ticks || block>255 ||
        !mailbox->bus_address || (mailbox->bus_address&15)) { return PI5_REPLY_INVALID; }
    if (mailbox->blocked) { return PI5_REPLY_BLOCKED; }
    if (!(io->read(base,RX_STATUS)&RX_EMPTY) || (io->read(base,TX_STATUS)&TX_FULL)) { return PI5_REPLY_BUSY; }
    volatile uint32_t *m=mailbox->message;
    for (unsigned i=0;i<PI5_MESSAGE_WORDS;++i) { m[i]=0; }
    m[0]=160;m[2]=0x30020;m[3]=136;m[4]=4;m[5]=block;
    uint32_t address=mailbox->bus_address|PROPERTY_CHANNEL;
    io->barrier();uint64_t start=io->ticks();io->write(base,TX_WRITE,address);
    for (unsigned polls=0;polls<2000000 && io->ticks()-start<timeout_ticks;++polls) {
        if (io->read(base,RX_STATUS)&RX_EMPTY) { continue; }
        if (io->read(base,RX_READ)!=address) { mailbox->blocked=true;return PI5_REPLY_MISMATCH; }
        io->barrier();
        if (m[1]!=RESPONSE_OK || !(m[4]&RESPONSE_OK) || m[6]) { return PI5_REPLY_REJECTED; }
        if (m[0]!=160 || m[2]!=0x30020 || m[3]!=136 || m[4]!=(RESPONSE_OK|136u) || m[5]!=block || m[39]) {
            return PI5_REPLY_INVALID;
        }
        for (unsigned i=0;i<128;++i) { out[i]=(unsigned char)(m[7+i/4]>>(8*(i%4))); }
        return PI5_REPLY_OK;
    }
    mailbox->blocked=true;return PI5_REPLY_TIMEOUT;
}

static enum pi5_reply transfer(struct pi5_mailbox *mailbox,const struct pi5_mailbox_io *io,
                               uintptr_t base,uint64_t timeout_ticks,enum pi5_property property,
                               bool set,uint32_t input,uint32_t *result)
{
    mailbox->trace=(struct pi5_mailbox_trace){.property=property,.set=set,.expected=input};
    if (mailbox->blocked) { return PI5_REPLY_BLOCKED; }
    if (!timeout_ticks || !mailbox->bus_address || (mailbox->bus_address&15)) { return PI5_REPLY_INVALID; }
    if (!(io->read(base,RX_STATUS)&RX_EMPTY) || (io->read(base,TX_STATUS)&TX_FULL)) {
        return PI5_REPLY_BUSY;
    }

    const bool reboot=property==PI5_REBOOT_FLAGS;
    const bool rtc=property!=PI5_THROTTLED && !reboot;
    const uint32_t selector=rtc ? (uint32_t)(property-PI5_RTC_TIME) : 0;
    const uint32_t tag=rtc ? (set ? 0x38087 : 0x30087) :
                       reboot ? (set ? 0x38064 : 0x30064) : 0x30046;
    const uint32_t value_bytes=rtc ? 8 : 4;
    const uint32_t end=5+value_bytes/4;
    const uint32_t message_bytes=(end+1)*4;
    volatile uint32_t *message=mailbox->message;
    message[0]=message_bytes;
    message[1]=0;
    message[2]=tag;
    message[3]=value_bytes;
    message[4]=0;
    message[5]=reboot ? input : selector; /* Throttle reads use a zero sticky-bit clear mask. */
    message[6]=input;
    message[end]=0;
    uint32_t address=mailbox->bus_address|PROPERTY_CHANNEL;
    io->barrier();
    uint64_t start=io->ticks();
    io->write(base,TX_WRITE,address);
    for (unsigned polls=0; polls<2000000 && io->ticks()-start<timeout_ticks; ++polls) {
        if (io->read(base,RX_STATUS)&RX_EMPTY) { continue; }
        if (io->read(base,RX_READ)!=address) {
            mailbox->blocked=true;
            return PI5_REPLY_MISMATCH;
        }
        io->barrier();
        const uint32_t tag_response=message[4];
        struct pi5_mailbox_trace *trace=&mailbox->trace;
        trace->received=true;
        trace->status=message[1];
        trace->tag_status=tag_response;
        const uint32_t reply_bytes=tag_response&~RESPONSE_OK;
        /* RTC properties may return a short value or just acknowledge a SET.
         * There is one tag in flight, and the SET result is checked by GET. */
        bool short_reply=(rtc && reply_bytes==4) || ((rtc || reboot) && set && !reply_bytes);
        if (rtc && reply_bytes==4) {
            trace->selector=0;
            trace->value=message[5];
        } else if (rtc && !reply_bytes) {
            trace->selector=0;
            trace->value=0;
        } else {
            trace->selector=message[5];
            trace->value=message[end-1];
        }
        if (trace->status!=RESPONSE_OK || !(tag_response&RESPONSE_OK)) { return PI5_REPLY_REJECTED; }
        if (message[0]!=message_bytes || message[2]!=tag || message[3]!=value_bytes ||
            (reply_bytes!=value_bytes && !short_reply) || message[end] ||
            (rtc && reply_bytes && trace->selector && trace->selector!=selector)) { return PI5_REPLY_INVALID; }
        uint32_t value=trace->value;
        if (property==PI5_RTC_ALARM_ENABLE || property==PI5_RTC_ALARM_PENDING) { value&=1; }
        if (result) { *result=value; }
        return PI5_REPLY_OK;
    }
    /* The firmware may still own this buffer. Keep it reserved until reboot. */
    mailbox->blocked=true;
    return PI5_REPLY_TIMEOUT;
}

static enum pi5_reply bad_readback(struct pi5_mailbox *mailbox,uint32_t expected)
{
    mailbox->trace.readback_mismatch=true;
    mailbox->trace.expected=expected;
    return PI5_REPLY_INVALID;
}

enum pi5_reply pi5_property_read(struct pi5_mailbox *mailbox,const struct pi5_mailbox_io *io,
                                uintptr_t base,uint64_t timeout_ticks,enum pi5_property property,uint32_t *result)
{
    if ((unsigned)property>PI5_REBOOT_FLAGS || !result) { return PI5_REPLY_INVALID; }
    return transfer(mailbox,io,base,timeout_ticks,property,false,0,result);
}

enum pi5_reply pi5_rtc_set_time(struct pi5_mailbox *mailbox,const struct pi5_mailbox_io *io,
                               uintptr_t base,uint64_t timeout_ticks,uint32_t seconds,uint32_t *verified)
{
    if (seconds<UTC_FIRST_SET || !verified) { return PI5_REPLY_INVALID; }
    enum pi5_reply reply=transfer(mailbox,io,base,timeout_ticks,PI5_RTC_TIME,true,seconds,NULL);
    if (reply!=PI5_REPLY_OK) { return reply; }
    uint32_t readback;
    reply=pi5_property_read(mailbox,io,base,timeout_ticks,PI5_RTC_TIME,&readback);
    if (reply!=PI5_REPLY_OK) { return reply; }
    /* Allow the hardware clock to advance while the two requests complete. */
    if (readback<seconds || readback-seconds>2) { return bad_readback(mailbox,seconds); }
    *verified=readback;
    return PI5_REPLY_OK;
}

static enum pi5_reply set_and_check(struct pi5_mailbox *mailbox,const struct pi5_mailbox_io *io,
                                    uintptr_t base,uint64_t timeout,enum pi5_property property,uint32_t value)
{
    enum pi5_reply reply=transfer(mailbox,io,base,timeout,property,true,value,NULL);
    if (reply!=PI5_REPLY_OK) { return reply; }
    uint32_t readback;
    reply=pi5_property_read(mailbox,io,base,timeout,property,&readback);
    return reply==PI5_REPLY_OK && readback!=value ? bad_readback(mailbox,value) : reply;
}

enum pi5_reply pi5_tryboot_arm(struct pi5_mailbox *mailbox,const struct pi5_mailbox_io *io,
                             uintptr_t base,uint64_t timeout)
{
    uint32_t flags;
    enum pi5_reply r=pi5_property_read(mailbox,io,base,timeout,PI5_REBOOT_FLAGS,&flags);
    return r==PI5_REPLY_OK ? set_and_check(mailbox,io,base,timeout,PI5_REBOOT_FLAGS,flags|1u) : r;
}

static enum pi5_reply clear_alarm_pending(struct pi5_mailbox *mailbox,const struct pi5_mailbox_io *io,
                                          uintptr_t base,uint64_t timeout)
{
    enum pi5_reply reply=transfer(mailbox,io,base,timeout,PI5_RTC_ALARM_PENDING,true,1,NULL);
    if (reply!=PI5_REPLY_OK) { return reply; }
    uint32_t pending;
    reply=pi5_property_read(mailbox,io,base,timeout,PI5_RTC_ALARM_PENDING,&pending);
    return reply==PI5_REPLY_OK && pending ? bad_readback(mailbox,0) : reply;
}

enum pi5_reply pi5_rtc_disable_alarm(struct pi5_mailbox *mailbox,const struct pi5_mailbox_io *io,
                                    uintptr_t base,uint64_t timeout)
{
    enum pi5_reply reply=set_and_check(mailbox,io,base,timeout,PI5_RTC_ALARM_ENABLE,0);
    return reply==PI5_REPLY_OK ? clear_alarm_pending(mailbox,io,base,timeout) : reply;
}

enum pi5_reply pi5_rtc_arm_alarm(struct pi5_mailbox *mailbox,const struct pi5_mailbox_io *io,
                                uintptr_t base,uint64_t timeout,uint32_t seconds,bool relative,uint32_t *verified)
{
    if (!seconds || !verified) { return PI5_REPLY_INVALID; }
    uint32_t now,enabled;
    enum pi5_reply reply=pi5_property_read(mailbox,io,base,timeout,PI5_RTC_TIME,&now);
    if (reply!=PI5_REPLY_OK) { return reply; }
    /* A relative alarm uses the PMIC's running counter even before UTC is set. */
    if (relative ? seconds>UINT32_MAX-now : now<UTC_FIRST_SET || seconds<=now) {
        return PI5_REPLY_ALARM_TIME;
    }
    uint32_t target=relative ? now+seconds : seconds;
    reply=pi5_property_read(mailbox,io,base,timeout,PI5_RTC_ALARM_ENABLE,&enabled);
    if (reply!=PI5_REPLY_OK) { return reply; }
    if (enabled) { return PI5_REPLY_ALARM_ACTIVE; }

    reply=clear_alarm_pending(mailbox,io,base,timeout);
    if (reply!=PI5_REPLY_OK) { return reply; }
    reply=set_and_check(mailbox,io,base,timeout,PI5_RTC_ALARM,target);
    if (reply!=PI5_REPLY_OK) { return reply; }
    reply=pi5_property_read(mailbox,io,base,timeout,PI5_RTC_TIME,&now);
    if (reply!=PI5_REPLY_OK) { return reply; }
    if (now>=target) { return PI5_REPLY_ALARM_TIME; }
    reply=set_and_check(mailbox,io,base,timeout,PI5_RTC_ALARM_ENABLE,1);
    if (reply!=PI5_REPLY_OK) {
        /* An unverified enable may have reached the PMIC. */
        struct pi5_mailbox_trace failed=mailbox->trace;
        if (!mailbox->blocked) { (void)pi5_rtc_disable_alarm(mailbox,io,base,timeout); }
        mailbox->trace=failed;
        return reply;
    }
    *verified=target;
    return PI5_REPLY_OK;
}
