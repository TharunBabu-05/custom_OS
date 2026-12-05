#include "firewall.h"
#include "net_wire.h"
#include <string.h>
#ifdef OUROS_KERNEL_TRACE
#include "flight.h"
#include "packet_capture.h"
#include "security_audit.h"
#endif

enum { FLOW_LIMIT=64, FIN=1, SYN=2, RST=4, ACK=16, FLOW_SYN=1,FLOW_REPLY,FLOW_OPEN };
struct flow {
    uint8_t source[16],target[16];
    uint64_t expires;
    uint16_t source_port,target_port;
    uint8_t family,protocol,stage,direction;
};
static struct flow flows[FLOW_LIMIT];
static struct uos_firewall_rule rules[UOS_FW_MAX];
static struct uos_firewall_info counters={.default_allow={1,1}};
static uint64_t clock_ms;

static bool prefix(const uint8_t *a,const uint8_t *b,unsigned bits)
{
    unsigned bytes=bits/8,extra=bits%8;
    return net_equal(a,b,bytes) && (!extra || !((a[bytes]^b[bytes])&(0xffu<<(8-extra))));
}

bool firewall_add(const struct uos_firewall_rule *r)
{
    if (!r || counters.rules==UOS_FW_MAX || r->direction<UOS_FW_IN || r->direction>UOS_FW_OUT ||
        r->allow>1 || (r->family!=4 && r->family!=6) || r->reserved || r->state>UOS_FW_ESTABLISHED ||
        r->source_prefix>(r->family==4 ? 32 : 128) || r->target_prefix>(r->family==4 ? 32 : 128) ||
        ((r->source_port || r->target_port) && r->protocol!=6 && r->protocol!=17)) { return false; }
    rules[counters.rules++]=*r;
    return true;
}
bool firewall_get(unsigned slot,struct uos_firewall_rule *out)
{
    if (!slot || slot>counters.rules || !out) { return false; }
    *out=rules[slot-1];return true;
}
bool firewall_remove(unsigned slot)
{
    if (!slot || slot>counters.rules) { return false; }
    for (unsigned i=slot;i<counters.rules;++i) { rules[i-1]=rules[i]; }
    --counters.rules;return true;
}
bool firewall_policy(unsigned direction,bool allow)
{
    if (direction<UOS_FW_IN || direction>UOS_FW_OUT) { return false; }
    counters.default_allow[direction-1]=allow;return true;
}
void firewall_clear(void)
{
    memset(flows,0,sizeof(flows));
    counters=(struct uos_firewall_info){.default_allow={1,1}};
    clock_ms=0;
}
void firewall_info(struct uos_firewall_info *out)
{
    *out=counters;
    for (unsigned i=0;i<FLOW_LIMIT;++i) { out->flows+=flows[i].expires>clock_ms; }
}

static struct flow *find_flow(const struct firewall_packet *p,unsigned direction,bool *reverse)
{
    size_t bytes=p->family==4 ? 4 : 16;
    for (unsigned i=0;i<FLOW_LIMIT;++i) {
        struct flow *f=&flows[i];
        if (f->expires<=clock_ms || f->family!=p->family || f->protocol!=p->protocol) { continue; }
        bool reply=direction!=f->direction;
        if (p->source_port==(reply ? f->target_port : f->source_port) &&
            p->target_port==(reply ? f->source_port : f->target_port) &&
            net_equal(p->source,reply ? f->target : f->source,bytes) &&
            net_equal(p->target,reply ? f->source : f->target,bytes)) {
            *reverse=reply;return f;
        }
    }
    return NULL;
}

static void track(struct flow *f,const struct firewall_packet *p,unsigned direction,bool reverse)
{
    if (p->protocol==6 && (p->flags&RST)) {
        if (f) { f->expires=0; }
        return;
    }
    if (!f) {
        if (p->protocol==6 && (p->flags&(SYN|ACK|FIN))!=SYN) { return; }
        for (unsigned i=0;i<FLOW_LIMIT;++i) {
            if (flows[i].expires<=clock_ms) { f=&flows[i];break; }
        }
        if (!f) { return; }
        *f=(struct flow){.family=p->family,.protocol=p->protocol,.source_port=p->source_port,
            .target_port=p->target_port,.direction=(uint8_t)direction,.stage=FLOW_SYN};
        unsigned bytes=p->family==4 ? 4 : 16;
        memcpy(f->source,p->source,bytes);memcpy(f->target,p->target,bytes);
    } else if (p->protocol==17 && reverse) { f->stage=FLOW_OPEN; }
    else if (p->protocol==6) {
        if (f->stage==FLOW_SYN && reverse && (p->flags&(SYN|ACK))==(SYN|ACK)) { f->stage=FLOW_REPLY; }
        else if (f->stage==FLOW_REPLY && !reverse && (p->flags&(SYN|ACK))==ACK) { f->stage=FLOW_OPEN; }
    }
    unsigned lifetime=p->protocol!=6 || f->stage!=FLOW_OPEN || (p->flags&FIN) ? 30000 : 300000;
    f->expires=UINT64_MAX-clock_ms<lifetime ? UINT64_MAX : clock_ms+lifetime;
}

bool firewall_check(unsigned direction,const struct firewall_packet *p,uint64_t now,bool record)
{
    if (now>clock_ms) { clock_ms=now; }
    if (direction<UOS_FW_IN || direction>UOS_FW_OUT || !p || !p->source || !p->target ||
        (p->family!=4 && p->family!=6)) { return false; }
    bool reverse=false;
    bool transport=p->protocol==6 || p->protocol==17;
    struct flow *flow=transport ? find_flow(p,direction,&reverse) : NULL;
    bool established=flow && (flow->stage>=FLOW_REPLY || (p->protocol==17 && reverse) ||
        (reverse && (p->flags&(SYN|ACK))==(SYN|ACK)));
    bool allow=counters.default_allow[direction-1]!=0;
    for (unsigned i=0;i<counters.rules;++i) {
        const struct uos_firewall_rule *r=&rules[i];
        if (r->direction==direction && r->family==p->family && (!r->protocol || r->protocol==p->protocol) &&
            (!r->state || r->state==(established ? UOS_FW_ESTABLISHED : UOS_FW_NEW)) &&
            (!r->source_port || r->source_port==p->source_port) && (!r->target_port || r->target_port==p->target_port) &&
            prefix(r->source,p->source,r->source_prefix) && prefix(r->target,p->target,r->target_prefix)) {
            allow=r->allow!=0;break;
        }
    }
    if (record) {
        if (allow) {
            ++counters.allowed[direction-1];
            if (transport) { track(flow,p,direction,reverse); }
        } else {
            ++counters.dropped[direction-1];
#ifdef OUROS_KERNEL_TRACE
            uint64_t fields=(uint64_t)direction<<48|(uint64_t)p->family<<40|(uint64_t)p->protocol<<32|
                            (uint32_t)p->source_port<<16|p->target_port;
            audit_record(UOS_AUDIT_FIREWALL,0,0,fields);
#endif
        }
    }
    return allow;
}

bool firewall_frame(unsigned direction,const void *frame,size_t bytes,uint64_t now)
{
    const uint8_t *wire=frame;
    if (!wire || bytes<14 || direction<UOS_FW_IN || direction>UOS_FW_OUT) { return false; }
    unsigned type=net_be16(wire+12);
#ifdef OUROS_KERNEL_TRACE
    packet_capture_frame(direction,type,frame,bytes);
    if (direction==UOS_FW_IN) { flight_rx(type,bytes); }
#endif
    if (type!=0x0800 && type!=0x86dd) { return true; }
    /* Leave validation of unrelated traffic to the receiving protocol when
     * the administrator has not enabled filtering for this direction. */
    bool unclassified=counters.default_allow[direction-1]!=0;
    for (unsigned i=0;i<counters.rules && unclassified;++i) {
        if (rules[i].direction==direction && rules[i].family==(type==0x0800 ? 4 : 6)) { unclassified=false; }
    }
    const uint8_t *ip=wire+14;
    bytes-=14;
    struct firewall_packet parsed={0};
    unsigned header,payload;
    if (type==0x0800) {
        if (bytes<20 || ip[0]>>4!=4) { return unclassified; }
        header=(ip[0]&15u)*4;
        unsigned length=net_be16(ip+2);
        if (header<20 || length<header || length>bytes || (net_be16(ip+6)&0xbfffu) ||
            net_checksum(ip,header,0)) { return unclassified; }
        payload=length-header;
        parsed.family=4;parsed.protocol=ip[9];parsed.source=ip+12;parsed.target=ip+16;
    } else {
        if (bytes<40 || ip[0]>>4!=6 || net_be16(ip+4)>bytes-40) { return unclassified; }
        header=40;payload=net_be16(ip+4);
        parsed.family=6;parsed.protocol=ip[6];parsed.source=ip+8;parsed.target=ip+24;
        /* The IPv6 transport currently accepts a fixed header only. */
        if (parsed.protocol!=6 && parsed.protocol!=17 && parsed.protocol!=58) { return unclassified; }
    }
    const uint8_t *transport=ip+header;
    if (parsed.protocol==6 || parsed.protocol==17) {
        bool tcp=parsed.protocol==6;
        if (payload<(tcp ? 20u : 8u) || (tcp && ((transport[12]>>4)<5 || (transport[12]>>4)*4u>payload)) ||
            (!tcp && net_be16(transport+4)!=payload)) { return unclassified; }
        parsed.source_port=(uint16_t)net_be16(transport);parsed.target_port=(uint16_t)net_be16(transport+2);
        if (!parsed.source_port || !parsed.target_port) { return unclassified; }
        if (tcp) { parsed.flags=transport[13]; }
        if (tcp || parsed.family==6 || net_be16(transport+6)) {
            unsigned sum=parsed.protocol+payload;
            unsigned addresses=parsed.family==4 ? 8 : 32;
            for (unsigned i=0;i<addresses;i+=2) { sum+=net_be16(parsed.source+i); }
            if (net_checksum(transport,payload,sum)) { return unclassified; }
        }
    }
    return firewall_check(direction,&parsed,now,true);
}
