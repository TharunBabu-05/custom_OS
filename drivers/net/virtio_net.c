/* Modern virtio-mmio split queues. Polled ownership on the boot CPU. */
#include "virtio_net.h"
#include "app_args.h"
#include "netprobe.h"
#include "network_session.h"
#include "network_worker.h"
#include "firewall.h"
#include "ethernet_ipv4.h"
#include "net_wire.h"
#include "tcp.h"
#include "udp.h"
#include "console.h"
#include "crypto.h"
#include "cpu.h"
#include "memory.h"
#include "mmu.h"
#include "resources.h"
#include "ipv6.h"
#include "dhcp6.h"
#include "mdns.h"
#include "tunnel.h"
#include <string.h>

enum {
    QUEUE_SIZE=8,BUF_SIZE=1536,NET_HEADER=12,
    MAGIC=0,VERSION=4,DEVICE=8,FEATURES=0x10,FEATURE_SEL=0x14,
    DRIVER_FEATURES=0x20,DRIVER_FEATURE_SEL=0x24,QUEUE_SEL=0x30,QUEUE_MAX=0x34,
    QUEUE_NUM=0x38,QUEUE_READY=0x44,NOTIFY=0x50,IRQ_STATUS=0x60,IRQ_ACK=0x64,
    STATUS=0x70,DESC_ADDR=0x80,AVAIL_ADDR=0x90,USED_ADDR=0xa0,
    CONFIG_GENERATION=0xfc,CONFIG=0x100
};
struct descriptor { uint64_t address;uint32_t length;uint16_t flags,next; };
struct queue {
    struct descriptor descriptors[QUEUE_SIZE] __attribute__((aligned(16)));
    struct { uint16_t flags,index,ring[QUEUE_SIZE],event; } available;
    volatile struct { uint16_t flags,index;struct { uint32_t id,length; } ring[QUEUE_SIZE]; } used;
    unsigned char buffers[QUEUE_SIZE][BUF_SIZE] __attribute__((aligned(16)));
};
struct transport {
    uintptr_t base;
    struct queue *queues;
    unsigned pages,ticket;
};
static struct transport nic,rng;
static uint16_t rx_index,tx_index,rng_index;
static bool tx_pending,ready,sockets;
static unsigned char mac[6];
static struct dhcp_client dhcp;
static struct netprobe probe;
static struct dns_query dns;
static struct dns_cache dns_cache;
static uint64_t dns_scope;
static uint64_t dns_socket,dns_retry,dns_deadline;
static struct ethernet_ipv4 ipv4;
static struct ip_route_table routes;
static struct ipv6_link ipv6;
static struct dhcp6 dhcp6;
static struct mdns mdns;
static uint8_t static_ip[4];
static unsigned static_prefix;
enum { LOCAL_IFACE=1,VIRTIO_IFACE=2,DNS_OWNER=2 };
static enum block_result outcome;
static uint64_t lease_origin,received,sent;

static void fence(void) { __asm__ volatile("dmb sy" ::: "memory"); }
static uint32_t read_reg(uintptr_t base,unsigned off)
{
    uint32_t result=*(volatile uint32_t *)(base+off);fence();return result;
}
static void write_reg(uintptr_t base,unsigned off,uint32_t value)
{ fence();*(volatile uint32_t *)(base+off)=value; }
static void store_address(uintptr_t base,unsigned off,const void *address)
{
    uintptr_t a=(uintptr_t)address;
    write_reg(base,off,(uint32_t)a);write_reg(base,off+4,(uint32_t)(a>>32));
}
static void ack(uintptr_t base)
{
    uint32_t irq=read_reg(base,IRQ_STATUS);
    if (irq) { write_reg(base,IRQ_ACK,irq); }
}
static bool reset(uintptr_t base)
{
    write_reg(base,STATUS,0);
    uint64_t start=timer_ticks(),limit=timer_frequency()/5;
    do {
        if (!read_reg(base,STATUS)) { return true; }
    } while (timer_ticks()-start<limit);
    return false;
}
static bool release(struct transport *t)
{
    if (!t->base) { return true; }
    if (!reset(t->base)) { return false; }
    if (!resource_release(t->ticket) || !page_free_run((uintptr_t)t->queues,t->pages)) { return false; }
    *t=(struct transport){0};return true;
}
static bool queue_start(uintptr_t base,unsigned port,struct queue *q)
{
    write_reg(base,QUEUE_SEL,port);
    if (read_reg(base,QUEUE_READY) || read_reg(base,QUEUE_MAX)<QUEUE_SIZE) { return false; }
    q->available.flags=1;
    write_reg(base,QUEUE_NUM,QUEUE_SIZE);
    store_address(base,DESC_ADDR,q->descriptors);
    store_address(base,AVAIL_ADDR,&q->available);
    store_address(base,USED_ADDR,(const void *)&q->used);
    write_reg(base,QUEUE_READY,1);
    return read_reg(base,QUEUE_READY)==1;
}
static bool attach(struct transport *t,unsigned device,unsigned queues,uint32_t features,const char *owner)
{
    if (t->base || !mmu_enabled() || !timer_frequency()) { return false; }
    uintptr_t base=0;
    for (unsigned i=0;i<32;++i) {
        uintptr_t candidate=0x0a000000UL+i*0x200;
        if (read_reg(candidate,MAGIC)==0x74726976 && read_reg(candidate,VERSION)==2 &&
            read_reg(candidate,DEVICE)==device) { base=candidate;break; }
    }
    if (!base) { return false; }
    unsigned pages=(unsigned)((queues*sizeof(struct queue)+PAGE_SIZE-1)/PAGE_SIZE);
    uint64_t physical;
    if (!page_pool_alloc(PAGE_POOL_DMA,pages,(struct memory_range){0,PMM_ADDRESS_LIMIT},&physical)) {
        if (page_pool_range(PAGE_POOL_DMA).size || !page_alloc_run(pages,&physical)) { return false; }
    }
    const struct resource_range ranges[]={{RESOURCE_MMIO,0,base,0x200},{RESOURCE_DMA_MEMORY,0,physical,pages*PAGE_SIZE}};
    unsigned ticket=mmu_dma_buffer(physical,pages*PAGE_SIZE) ? resource_acquire(owner,ranges,2) : 0;
    if (!ticket) { (void)page_free_run(physical,pages);return false; }
    *t=(struct transport){base,(void *)(uintptr_t)physical,pages,ticket};
    crypto_wipe(t->queues,pages*PAGE_SIZE);
    if (!reset(base)) { return false; }
    write_reg(base,STATUS,3);
    write_reg(base,FEATURE_SEL,1);bool modern=(read_reg(base,FEATURES)&1)!=0;
    write_reg(base,FEATURE_SEL,0);
    if (!modern || (read_reg(base,FEATURES)&features)!=features) { goto fail; }
    write_reg(base,DRIVER_FEATURE_SEL,0);write_reg(base,DRIVER_FEATURES,features);
    write_reg(base,DRIVER_FEATURE_SEL,1);write_reg(base,DRIVER_FEATURES,1);
    write_reg(base,STATUS,11);
    if (!(read_reg(base,STATUS)&8)) { goto fail; }
    for (unsigned i=0;i<queues;++i) { if (!queue_start(base,i,&t->queues[i])) { goto fail; } }
    write_reg(base,STATUS,15);
    return true;
fail:
    (void)release(t);return false;
}
static void submit(struct transport *t,unsigned port,unsigned id,unsigned length,bool input)
{
    struct queue *q=&t->queues[port];
    q->descriptors[id]=(struct descriptor){(uintptr_t)q->buffers[id],length,input ? 2 : 0,0};
    uint16_t index=q->available.index;
    q->available.ring[index%QUEUE_SIZE]=(uint16_t)id;
    fence();q->available.index=(uint16_t)(index+1);
}
static int pop(struct queue *q,uint16_t *index,unsigned *length)
{
    uint16_t delta=(uint16_t)(q->used.index-*index);
    if (!delta) { return -1; }
    fence();
    unsigned slot=(*index)++%QUEUE_SIZE;
    uint32_t id=q->used.ring[slot].id;
    *length=q->used.ring[slot].length;
    return delta<=QUEUE_SIZE && id<QUEUE_SIZE ? (int)id : -2;
}
static bool rng_online,rng_busy,rng_scanned;
bool virtio_rng_ready(void)
{
    if (!rng_scanned && mmu_enabled()) {
        rng_scanned=true;rng_online=attach(&rng,4,1,0,"virtio-rng");rng_index=0;
    }
    return rng_online;
}
enum block_result virtio_rng_read(void *out,size_t bytes)
{
    if (!out || !bytes || bytes>256) { return BLOCK_ARGUMENT; }
    crypto_wipe(out,bytes);
    if (rng_busy || !virtio_rng_ready()) { return BLOCK_NOT_READY; }
    rng_busy=true;
    size_t at=0;
    while (at<bytes) {
        submit(&rng,0,0,(unsigned)(bytes-at),true);
        write_reg(rng.base,NOTIFY,0);
        uint64_t start=timer_ticks(),limit=timer_frequency()/2;
        int id;unsigned length;
        do { id=pop(rng.queues,&rng_index,&length); } while (id==-1 && timer_ticks()-start<limit);
        if (id!=0 || !length || length>bytes-at) {
            crypto_wipe(out,bytes);
            rng_online=false;rng_busy=false;return id==-1 ? BLOCK_TIMEOUT : BLOCK_IO;
        }
        for (unsigned i=0;i<length;++i) { ((unsigned char *)out)[at+i]=rng.queues->buffers[0][i]; }
        crypto_wipe(rng.queues->buffers[0],length);
        at+=length;ack(rng.base);
    }
    rng_busy=false;return BLOCK_OK;
}
static uint64_t milliseconds(void *ctx);
static enum block_result frame_send(void *ctx,const void *frame,size_t bytes)
{
    (void)ctx;
    if (!nic.base || bytes<14 || bytes>BUF_SIZE-NET_HEADER) { return BLOCK_ARGUMENT; }
    const uint8_t *p=frame;
    unsigned type=net_be16(p+12);
    size_t ip_bytes=type==0x86dd && bytes>=54 ? 40+net_be16(p+18) :
                    type==0x0800 && bytes>=34 ? net_be16(p+16) : 0;
    if (ip_bytes && tunnel_route(p+14,bytes-14)) {
        if (ip_bytes>bytes-14 || !firewall_frame(UOS_FW_OUT,frame,bytes,milliseconds(NULL))) { return BLOCK_OK; }
        return tunnel_output(p+14,ip_bytes)==FS_AGAIN ? BLOCK_NOT_READY : BLOCK_OK;
    }
    struct queue *q=&nic.queues[1];
    if (tx_pending) {
        unsigned length;int id=pop(q,&tx_index,&length);
        if (id==-1) { return BLOCK_NOT_READY; }
        if (id!=0 || length) { return BLOCK_IO; }
        tx_pending=false;
    }
    if (!firewall_frame(UOS_FW_OUT,frame,bytes,milliseconds(NULL))) { return BLOCK_OK; }
    unsigned char *buffer=q->buffers[0];
    crypto_wipe(buffer,NET_HEADER);
    for (size_t i=0;i<bytes;++i) { buffer[NET_HEADER+i]=((const unsigned char *)frame)[i]; }
    submit(&nic,1,0,(unsigned)bytes+NET_HEADER,false);
    write_reg(nic.base,NOTIFY,1);tx_pending=true;++sent;
    return BLOCK_OK;
}
static uint64_t milliseconds(void *ctx)
{ (void)ctx;uint64_t hz=timer_frequency(),now=timer_ticks();return (now/hz)*1000+((now%hz)*1000)/hz; }
static void receive_transport6(void *ctx,unsigned protocol,const uint8_t *mac_address,const uint8_t *from,
    const uint8_t *to,const void *packet,size_t bytes)
{
    (void)ctx;
    if (!sockets) { return; }
    if (protocol==6) { tcp_receive6(mac_address,from,to,packet,bytes); }
    else { udp_receive6(mac_address,from,to,packet,bytes,milliseconds(NULL)); }
}
static const uint8_t tunnel_mac[6]={2,0,0,0,0,1};
static uint8_t tunnel_mac4[6];
static uint64_t forward_deadline,forward_retry,forwarded_to_tunnel,forwarded_from_tunnel;
static void tunnel_consumed(void)
{ tunnel_input_done();forward_deadline=forward_retry=0; }
static void tunnel_ingress(uint64_t now)
{
    size_t bytes;
    const uint8_t *ip=tunnel_input(&bytes);
    if (!ip) { return; }
    uint8_t frame[14+UOS_TUN_MTU];
    memcpy(frame,mac,6);memcpy(frame+6,tunnel_mac,6);memcpy(frame+14,ip,bytes);
    bool v6=ip[0]!=0x45;
    if (!v6 && tunnel_mac4[0]) { memcpy(frame+6,tunnel_mac4,6); }
    net_put16(frame+12,v6 ? 0x86dd : 0x0800);
    if (!firewall_frame(UOS_FW_IN,frame,bytes+14,now)) { tunnel_consumed();return; }
    if (v6) {
        const uint8_t *target=ip+24;
        if (net_equal(target,ipv6.local.bytes,16) || net_equal(target,ipv6.global.bytes,16) ||
            net_equal(target,ipv6.leased.bytes,16)) {
            ipv6_receive(&ipv6,frame,bytes+14,now,frame_send,receive_transport6,NULL);
        } else if (tunnel_forwarding() && ip[7]>1 && !(target[0]==0xfe && (target[1]&0xc0)==0x80) &&
                   !(ip[8]==0xfe && (ip[9]&0xc0)==0x80) && !tunnel_peer6(target)) {
            struct ip_route_entry route;
            if (ip_route_lookup(&routes,6,target,now,0,&route) && route.interface==VIRTIO_IFACE) {
                static const uint8_t zero[16]={0};
                const uint8_t *next=net_equal(route.gateway,zero,16) ? target : route.gateway;
                const uint8_t *neighbor=ipv6_neighbor(&ipv6,next,now);
                if (neighbor) {
                    memcpy(frame,neighbor,6);memcpy(frame+6,mac,6);--frame[21];
                    enum block_result sent=frame_send(NULL,frame,bytes+14);
                    if (sent==BLOCK_NOT_READY) { return; }
                    if (sent==BLOCK_OK) { ++forwarded_from_tunnel; }
                } else if (ipv6.local.active) {
                    if (!forward_deadline) { forward_deadline=now+1000; }
                    if (now<forward_deadline) {
                        if (now>=forward_retry &&
                            ipv6_discover(&ipv6,ipv6.local.bytes,next,frame_send,NULL)==BLOCK_OK) { forward_retry=now+250; }
                        return;
                    }
                }
            }
        }
    } else if (net_equal(ip+16,ipv4.address,4)) {
        udp_receive(frame,bytes+14,now);tcp_receive(frame,bytes+14);
        uint8_t reply[14+UOS_TUN_MTU];
        size_t n=ethernet_ipv4_reply(&ipv4,mac,frame,bytes+14,reply,sizeof(reply));
        if (n) { (void)frame_send(NULL,reply,n); }
    }
    tunnel_consumed();
}
static bool virtual_forward(const uint8_t *frame,size_t bytes)
{
    if (!tunnel_forwarding() || bytes<54 || net_be16(frame+12)!=0x86dd || !net_equal(frame,mac,6)) { return false; }
    const uint8_t *ip=frame+14;size_t length=40+net_be16(ip+4);
    if (!tunnel_route(ip,bytes-14)) { return false; }
    if (length<=bytes-14 && length<=UOS_TUN_MTU && ip[7]>1 &&
        !(ip[8]==0xfe && (ip[9]&0xc0)==0x80) && !(ip[24]==0xfe && (ip[25]&0xc0)==0x80)) {
        uint8_t copy[UOS_TUN_MTU];memcpy(copy,ip,length);--copy[7];
        if (tunnel_output(copy,length)==FS_OK) { ++forwarded_to_tunnel; }
    }
    return true;
}
static enum block_result poll(void *ctx)
{
    (void)ctx;
    for (unsigned i=0;i<QUEUE_SIZE;++i) {
        unsigned size;int id=pop(nic.queues,&rx_index,&size);
        if (id==-1) { break; }
        if (id<0 || size>BUF_SIZE) { return BLOCK_IO; }
        const unsigned char *p=nic.queues->buffers[id]+NET_HEADER;
        if (size>=NET_HEADER+14 && !p[-12] && !p[-11] &&
            firewall_frame(UOS_FW_IN,p,size-NET_HEADER,milliseconds(NULL))) {
            size_t bytes=size-NET_HEADER;
            ++received;
            uint64_t now=milliseconds(NULL);
            struct link_datagram datagram;
            if (sockets && !net_equal(p+6,mac,6) && link_udp_read(p,bytes,&datagram)) {
                if (datagram.family==4 && tunnel_peer4(datagram.source) && !(p[6]&1)) { memcpy(tunnel_mac4,p+6,6); }
                const uint8_t *global=ipv6_global(&ipv6,now);
                mdns_receive(&mdns,&datagram,ipv4.address,global ? global : ipv6.local.active ? ipv6.local.bytes : NULL,now);
                if (ipv6.local.active && dhcp6_receive(&dhcp6,&datagram,ipv6.local.bytes,now)) {
                    if (!net_equal(ipv6.leased.bytes,dhcp6.address,16)) { ipv6.leased=(struct ipv6_address){0}; }
                    memcpy(ipv6.leased.bytes,dhcp6.address,16);ipv6.leased.valid=dhcp6.expires;ipv6.leased.preferred=dhcp6.preferred;
                }
            }
            if (net_be16(p+12)==0x86dd) {
                if (!virtual_forward(p,bytes)) {
                    ipv6_receive(&ipv6,p,bytes,now,frame_send,receive_transport6,NULL);
                }
                submit(&nic,0,(unsigned)id,BUF_SIZE,true);
                write_reg(nic.base,NOTIFY,0);
                continue;
            }
            dhcp_receive(&dhcp,p,bytes);
            netprobe_receive(&probe,p,bytes);
            if (sockets) {
                udp_receive(p,bytes,milliseconds(NULL));tcp_receive(p,bytes);
                unsigned char reply[BUF_SIZE];
                size_t n=ethernet_ipv4_reply(&ipv4,mac,p,bytes,reply,sizeof(reply));
                if (n && (net_be16(p+12)!=0x806 || probe.claim_only) && frame_send(NULL,reply,n)==BLOCK_IO) { return BLOCK_IO; }
            }
        }
        submit(&nic,0,(unsigned)id,BUF_SIZE,true);
        write_reg(nic.base,NOTIFY,0);
    }
    ack(nic.base);return BLOCK_OK;
}
static bool link_ready(void *ctx)
{ (void)ctx;return nic.base && (read_reg(nic.base,STATUS)&0xcf)==15; }
static enum block_result pause_us(void *ctx,unsigned delay)
{
    (void)ctx;
    uint64_t start=milliseconds(NULL),ms=(delay+999)/1000;
    do { if (!network_worker_pause()) { return BLOCK_NOT_READY; } } while (milliseconds(NULL)-start<ms);
    return BLOCK_OK;
}
static enum block_result probe_send(void *ctx,enum netprobe_packet kind,unsigned seq,const void *frame,size_t bytes)
{
    if (!netprobe_packet_valid(&probe,kind,seq,frame,bytes)) { return BLOCK_ARGUMENT; }
    return frame_send(ctx,frame,bytes);
}
static enum block_result udp_send_frame(void *ctx,const struct udp_packet *packet)
{
    unsigned char frame[42+UDP_DNS_BYTES];size_t bytes;
    return udp_encode_extended(packet,frame,sizeof(frame),&bytes) ? frame_send(ctx,frame,bytes) : BLOCK_ARGUMENT;
}
static enum block_result tcp_send_frame(void *ctx,const struct tcp_packet *packet)
{
    unsigned char frame[TCP_FRAME_MAX];size_t bytes;
    return tcp_encode(packet,frame,sizeof(frame),&bytes) ? frame_send(ctx,frame,bytes) : BLOCK_ARGUMENT;
}
static enum block_result udp_send6_frame(void *ctx,const struct udp_packet *p)
{
    const uint8_t *neighbor=p->peer_mac;
    if (!neighbor && tunnel_peer6(p->peer_ip)) { neighbor=tunnel_mac; }
    if (!neighbor) { return ipv6_discover(&ipv6,p->local_ip,p->peer_ip,frame_send,ctx); }
    unsigned char frame[IPV6_ETH_HEADER+8+UOS_UDP_MAX_BYTES];
    size_t size=p->bytes+8;
    size_t bytes=ipv6_header(frame,sizeof(frame),p->local_mac,neighbor,p->local_ip,p->peer_ip,17,64,size);
    if (!bytes || !p->local_port || !p->peer_port) { return BLOCK_ARGUMENT; }
    unsigned char *u=frame+IPV6_ETH_HEADER;
    net_put16(u,p->local_port);net_put16(u+2,p->peer_port);net_put16(u+4,(unsigned)size);net_put16(u+6,0);
    if (p->bytes) { memcpy(u+8,p->payload,p->bytes); }
    unsigned sum=ipv6_checksum(p->local_ip,p->peer_ip,17,u,size);
    net_put16(u+6,sum ? sum : 65535);return frame_send(ctx,frame,bytes);
}
static enum block_result tcp_send6_frame(void *ctx,const struct tcp_packet *p)
{
    const uint8_t *neighbor=p->peer_mac;
    if (!neighbor && tunnel_peer6(p->peer_ip)) { neighbor=tunnel_mac; }
    if (!neighbor) { return ipv6_discover(&ipv6,p->local_ip,p->peer_ip,frame_send,ctx); }
    unsigned char frame[IPV6_ETH_HEADER+TCP_HEADER_MAX+UOS_TCP_MAX_BYTES],*segment=frame+IPV6_ETH_HEADER;
    size_t size=tcp_segment_encode(p,segment,sizeof(frame)-IPV6_ETH_HEADER);
    if (!size) { return BLOCK_ARGUMENT; }
    size_t bytes=ipv6_header(frame,sizeof(frame),p->local_mac,neighbor,p->local_ip,p->peer_ip,6,64,size);
    if (!bytes) { return BLOCK_ARGUMENT; }
    net_put16(segment+16,ipv6_checksum(p->local_ip,p->peer_ip,6,segment,size));
    return frame_send(ctx,frame,bytes);
}
int64_t qemu_ipv6_socket(uint64_t owner,unsigned operation,const struct uos_ipv6_peer *peer)
{
    if (!ready || !ipv6.local.active) { return UOS_ENETDOWN; }
    if (operation==UOS_IPV6_TCP_LISTEN) { return tcp_listen6(owner,peer->port); }
    unsigned char source[16],hop[16];
    uint64_t now=milliseconds(NULL);
    struct ip_route_entry route;
    if (ip_route_lookup(&routes,IP_ROUTE_V6,peer->address,now,0,&route) && route.interface==LOCAL_IFACE) {
        memcpy(source,peer->address,16);memcpy(hop,peer->address,16);
    } else if (tunnel_peer6(peer->address)) {
        const uint8_t *local=peer->address[0]==0xfe && (peer->address[1]&0xc0)==0x80 ? ipv6.local.bytes : ipv6_global(&ipv6,now);
        if (!local) { return UOS_EHOSTUNREACH; }
        memcpy(source,local,16);memcpy(hop,peer->address,16);
    } else if (!ipv6_route(&ipv6,peer->address,now,source,hop)) { return UOS_EHOSTUNREACH; }
    return operation==UOS_IPV6_TCP_OPEN ? tcp_open6(owner,peer,source,hop,now) : udp_open6(owner,peer,source,hop);
}
bool qemu_loopback_route(unsigned cpu)
{
    const uint8_t address[16]={[15]=1};
    struct ip_route_entry route;
    return ip_route_lookup(&routes,IP_ROUTE_V6,address,0,cpu,&route) && route.interface==LOCAL_IFACE;
}
static void ipv4_routes(const struct dhcp_lease *lease)
{
    struct ip_route_entry route={.family=IP_ROUTE_V4,.interface=VIRTIO_IFACE,.prefix=ipv4.prefix};
    memcpy(route.network,lease->address,4);
    (void)ip_route_set(&routes,&route);
    if (!lease->have_router) { return; }
    route.prefix=0;route.metric=100;memcpy(route.gateway,lease->router,4);
    if (ip_route_set(&routes,&route)) { (void)udp_set_gateway(route.gateway);(void)tcp_set_gateway(route.gateway); }
}
static const struct netprobe_io probe_io={NULL,probe_send,poll,pause_us,milliseconds,link_ready};
static void finish_dns(enum dns_status status)
{
    if (dns_socket) { (void)udp_close(DNS_OWNER,dns_socket);dns_socket=0; }
    dns.status=status;
    dns_cache_put(&dns_cache,dns_scope,&dns,milliseconds(NULL));
}
static void service_dns(uint64_t now)
{
    if (!dns_socket) { return; }
    unsigned char packet[DNS_MESSAGE_MAX];
    int64_t bytes=udp_recv(DNS_OWNER,dns_socket,packet,sizeof(packet));
    if (bytes>=0) { dns_receive(&dns,packet,(size_t)bytes); }
    if (dns.seen) { finish_dns(dns.observed_status);return; }
    if (now>=dns_deadline) { finish_dns(DNS_TIMEOUT);return; }
    if (now<dns_retry) { return; }
    if (dns.sent==3) { finish_dns(DNS_TIMEOUT);return; }
    size_t length;
    if (dns_encode(&dns,packet,sizeof(packet),&length)!=BLOCK_OK) { finish_dns(DNS_UNSUPPORTED);return; }
    int64_t result=udp_send(DNS_OWNER,dns_socket,packet,length,now);
    if (result==(int64_t)length) { dns.issued=dns.written=true;++dns.sent;dns_retry=now+2200; }
    else if (result!=UOS_EAGAIN && result!=UOS_ETIMEDOUT && result!=UOS_EHOSTUNREACH) { finish_dns(DNS_CANCELLED); }
}
static bool start_dns(const char *text)
{
    if (!ready || dns_socket) { return false; }
    struct app_args args;
    if (!app_args_parse(text,&args) || !args.count || args.count>3) { return false; }
    unsigned port=53;
    struct uos_udp_peer peer;
    if (args.count>=2) {
        if (!network_parse_ipv4(args.bytes+args.offset[1],peer.ipv4)) { return false; }
    } else if (dhcp.lease.have_dns) { memcpy(peer.ipv4,dhcp.lease.dns,4); }
    else { return false; }
    if (args.count==3 && (!app_args_uint(args.bytes+args.offset[2],65535,&port) || !port)) { return false; }
    peer.port=(uint16_t)port;
    dns_scope=((uint64_t)net_be16(peer.ipv4)<<32)|((uint64_t)net_be16(peer.ipv4+2)<<16)|port;
    if (dns_cache_get(&dns_cache,dns_scope,args.bytes,milliseconds(NULL),&dns)) { return true; }
    unsigned char entropy[32];
    struct dns_query next={0};
    bool ok=virtio_rng_read(entropy,sizeof(entropy))==BLOCK_OK && dns_begin(&next,args.bytes,entropy)==BLOCK_OK;
    crypto_wipe(entropy,sizeof(entropy));
    if (!ok) { return false; }
    peer.local_port=(uint16_t)next.port;
    int64_t socket=udp_open_dns(DNS_OWNER,&peer);
    if (socket<=0) { return false; }
    dns=next;dns_socket=(uint64_t)socket;dns_retry=milliseconds(NULL);dns_deadline=dns_retry+10000;
    return true;
}
static void run(void *ctx)
{
    (void)ctx;
    unsigned char entropy[64];
    outcome=BLOCK_NOT_READY;
    if (virtio_rng_read(entropy,sizeof(entropy))!=BLOCK_OK) { goto done; }
    const struct dhcp_io io={NULL,frame_send,poll,pause_us,milliseconds,link_ready};
    if (static_prefix) {
        memcpy(dhcp.lease.address,static_ip,4);
        net_put32(dhcp.lease.mask,UINT32_MAX<<(32-static_prefix));
        dhcp.lease.have_mask=true;dhcp.lease.seconds=UINT32_MAX;
        outcome=BLOCK_OK;
    } else { outcome=dhcp_probe_run(&io,mac,entropy,&dhcp); }
    if (outcome!=BLOCK_OK) { goto done; }
    lease_origin=milliseconds(NULL);
    const struct dhcp_lease *lease=&dhcp.lease;
    uint32_t mask=net_be32(lease->mask);
    if (!lease->have_mask || !mask || mask==UINT32_MAX ||
        !ethernet_ipv4_configure(&ipv4,lease->address,net_ipv4_prefix(mask)) || net_be32(ipv4.mask)!=mask) {
        outcome=BLOCK_UNSUPPORTED;goto done;
    }
    outcome=lease->have_router ? netprobe_gateway(&probe_io,mac,lease,entropy+10,lease_origin,&probe) :
        netprobe_claim(&probe_io,mac,lease,entropy+10,lease_origin,&probe);
    if (outcome!=BLOCK_OK) { goto done; }
    if (!udp_link_up(mac,lease->address,lease->mask) || !tcp_link_up(mac,lease->address,lease->mask,entropy+32)) {
        udp_link_down();outcome=BLOCK_IO;goto done;
    }
    sockets=ready=true;
    const struct ip_route_entry loop4={.family=IP_ROUTE_V4,.prefix=8,.interface=LOCAL_IFACE,.network={127}};
    const struct ip_route_entry loop6={.family=IP_ROUTE_V6,.prefix=128,.interface=LOCAL_IFACE,.network={[15]=1}};
    (void)ip_route_set(&routes,&loop4);(void)ip_route_set(&routes,&loop6);
    tcp_enable_loopback();udp_enable_loopback();
    ipv4_routes(lease);
    if (!mdns.query[0]) { (void)mdns_lookup(&mdns,"_ouros._tcp.local",milliseconds(NULL)); }
    uint32_t dhcp6_seed=net_be32(entropy+6);
    while (network_worker_pause()) {
        uint64_t now=milliseconds(NULL);
        if (!link_ready(NULL) || now-lease_origin>=(uint64_t)lease->seconds*1000) { outcome=BLOCK_NOT_READY;break; }
        outcome=netprobe_service(&probe_io,&probe);
        if (outcome!=BLOCK_OK) { break; }
        service_dns(now);
        tunnel_ingress(now);
        outcome=udp_service(udp_send_frame,NULL,now);
        if (outcome!=BLOCK_OK && outcome!=BLOCK_NOT_READY) { break; }
        outcome=tcp_service(tcp_send_frame,NULL,now);
        if (outcome!=BLOCK_OK && outcome!=BLOCK_NOT_READY) { break; }
        ipv6_service(&ipv6,now,frame_send,NULL);
        if (ipv6.managed && !dhcp6.state) { dhcp6_start(&dhcp6,mac,dhcp6_seed,now); }
        dhcp6_service(&dhcp6,mac,ipv6.local.active ? ipv6.local.bytes : NULL,now,frame_send,NULL);
        mdns_service(&mdns,mac,ipv4.address,ipv6.local.active ? ipv6.local.bytes : NULL,now,frame_send,NULL);
        for (unsigned i=0;i<IPV6_NEIGHBORS;++i) {
            const struct ipv6_neighbor *n=&ipv6.neighbors[i];
            if (n->expires>now) { tcp_neighbor6(n->address,n->mac);udp_neighbor6(n->address,n->mac,now); }
        }
        uint8_t peer[16];
        if (tunnel_get_peer6(peer) && !net_equal(peer,ipv6.local.bytes,16)) {
            tcp_neighbor6(peer,tunnel_mac);udp_neighbor6(peer,tunnel_mac,now);
        }
        outcome=udp_service6(udp_send6_frame,NULL,now);
        if (outcome!=BLOCK_OK && outcome!=BLOCK_NOT_READY) { break; }
        outcome=tcp_service6(tcp_send6_frame,NULL,now);
        if (outcome!=BLOCK_OK && outcome!=BLOCK_NOT_READY) { break; }
    }
done:
    crypto_wipe(entropy,sizeof(entropy));ready=false;
    if (dns_socket) { finish_dns(DNS_CANCELLED); }
    if (sockets) { udp_link_down();tcp_link_down();sockets=false; }
    netprobe_close(&probe);
    ip_route_remove_interface(&routes,LOCAL_IFACE);
    ip_route_remove_interface(&routes,VIRTIO_IFACE);
    if (!release(&nic)) { outcome=BLOCK_IO; }
}
static bool start(void)
{
    if (network_worker_active() || !virtio_rng_ready() || !attach(&nic,1,2,1u<<5,"virtio-net")) { return false; }
    uint32_t generation=read_reg(nic.base,CONFIG_GENERATION);
    for (unsigned i=0;i<6;++i) { mac[i]=*(volatile uint8_t *)(nic.base+CONFIG+i); }
    if (read_reg(nic.base,CONFIG_GENERATION)!=generation || (mac[0]&1)) { (void)release(&nic);return false; }
    rx_index=0;tx_index=0;received=sent=0;tx_pending=false;
    dhcp=(struct dhcp_client){0};probe=(struct netprobe){0};dns=(struct dns_query){0};dns_cache=(struct dns_cache){0};
    dhcp6=(struct dhcp6){0};mdns=(struct mdns){0};(void)mdns_configure(&mdns,"ouros.local",0);
    memset(tunnel_mac4,0,sizeof(tunnel_mac4));
    forward_deadline=forward_retry=forwarded_to_tunnel=forwarded_from_tunnel=0;
    ipv6_init(&ipv6,&routes,VIRTIO_IFACE,mac);
    for (unsigned i=0;i<QUEUE_SIZE;++i) { submit(&nic,0,i,BUF_SIZE,true); }
    write_reg(nic.base,NOTIFY,0);
    if (network_worker_start(run,NULL)) { return true; }
    (void)release(&nic);return false;
}
static void print_ip(const unsigned char ip[4])
{
    for (unsigned i=0;i<4;++i) { if (i) { console_putc('.'); }console_u64(ip[i]); }
}
static void print_ip6(const unsigned char ip[16])
{
    static const char hex[]="0123456789abcdef";
    for (unsigned i=0;i<16;++i) {
        if (i && !(i&1)) { console_putc(':'); }
        console_putc(hex[ip[i]>>4]);console_putc(hex[ip[i]&15]);
    }
}
static bool command(const char *s,const char *word)
{
    while (*word && *s==*word) { ++s;++word; }
    return !*word && (!*s || *s==' ');
}
bool qemu_network_command(const char *line)
{
    if (!command(line,"qnet")) { return false; }
    if (command(line,"qnet up") && !line[7]) {
        if (!network_worker_active()) { static_prefix=0; }
        console_write(start() ? "virtio-net DHCP started.\n" : "virtio-net unavailable. Check timer, device and virtio-rng.\n");
    } else if (command(line,"qnet static") && line[11]==' ') {
        bool ok=!network_worker_active() && network_parse_ipv4(line+12,static_ip);
        if (ok) { static_prefix=24;ok=start(); }
        console_write(ok ? "virtio-net static /24 started.\n" : "virtio-net static address unavailable.\n");
    } else if (command(line,"qnet down") && !line[9]) {
        bool stopped=!nic.base || network_worker_stop();
        if (stopped && nic.base) { stopped=release(&nic); }
        console_write(stopped ? "virtio-net stopped.\n" : "virtio-net teardown failed.\n");
    } else if (command(line,"qnet ping") && line[9]==' ') {
        unsigned char ip[4],entropy[32];
        bool ok=ready && network_parse_ipv4(line+10,ip) && virtio_rng_read(entropy,sizeof(entropy))==BLOCK_OK &&
            netprobe_ping_start(&probe,ip,entropy,milliseconds(NULL))==BLOCK_OK;
        crypto_wipe(entropy,sizeof(entropy));console_write(ok ? "virtio-net ping queued.\n" : "virtio-net ping unavailable.\n");
    } else if (command(line,"qnet dns") && line[8]==' ') {
        if (ready && mdns_lookup(&mdns,line+9,milliseconds(NULL))) { console_write("mDNS query queued. Use qnet mdns.\n"); }
        else { console_write(start_dns(line+9) ? "virtio-net DNS queued.\n" : "virtio-net DNS unavailable.\n"); }
    } else if (command(line,"qnet mdns host") && line[14]==' ') {
        struct app_args args;const char *name=0,*port=0;unsigned number=0;
        if (app_args_parse(line+15,&args) && args.count==2) {
            name=args.bytes+args.offset[0];port=args.bytes+args.offset[1];
            for (;*port && number<=65535;++port) {
                if (*port<'0' || *port>'9') { number=65536;break; }
                number=10*number+(unsigned)(*port-'0');
            }
        }
        console_write(ready && name && mdns_configure(&mdns,name,number) ? "mDNS host configured.\n" : "mDNS host rejected.\n");
    } else if (command(line,"qnet mdns resolve") && line[17]==' ') {
        console_write(ready && mdns_lookup(&mdns,line+18,milliseconds(NULL)) ? "mDNS query queued.\n" : "mDNS query rejected.\n");
    } else if (command(line,"qnet mdns browse") && !line[16]) {
        console_write(ready && mdns_lookup(&mdns,"_ouros._tcp.local",milliseconds(NULL)) ? "mDNS browse queued.\n" : "mDNS unavailable.\n");
    } else if (command(line,"qnet mdns") && !line[9]) {
        console_write("mDNS host=");console_write(mdns.host);console_write(" query=");console_write(mdns.query);
        bool valid=mdns.expires>milliseconds(NULL);
        console_write(" status=");console_write(valid ? "resolved" : "pending");
        if (valid) {
            console_write(" instance=");console_write(mdns.instance);console_write(" address=");print_ip(mdns.answer4);
            console_write(" ipv6=");print_ip6(mdns.answer6);console_write(" port=");console_u64(mdns.answer_port);
        }
        console_write(" conflicts=");console_u64(mdns.conflicts);console_write("\n");
    } else if (command(line,"qnet radvd") && line[10]==' ') {
        uint8_t prefix[16];
        console_write(ready && ipv6_parse(line+11,prefix) && ipv6_router(&ipv6,prefix,milliseconds(NULL)) ?
            "IPv6 router advertisements enabled.\n" : "IPv6 router prefix rejected.\n");
    } else if (command(line,"qnet dhcp6 up") && !line[13]) {
        uint32_t entropy;
        bool ok=ready && virtio_rng_read(&entropy,sizeof(entropy))==BLOCK_OK;
        if (ok) { dhcp6_start(&dhcp6,mac,entropy,milliseconds(NULL)); }
        console_write(ok ? "DHCPv6 solicitation queued.\n" : "DHCPv6 unavailable.\n");
    } else if (command(line,"qnet dhcp6") && !line[10]) {
        console_write("DHCPv6 state=");console_u64(dhcp6.state);console_write(" address=");
        print_ip6(ipv6.leased.bytes);console_write(ipv6.leased.active ? " active=yes\n" : " active=no\n");
    } else if (!line[4]) {
        console_write(ready ? "virtio-net ready address=" : "virtio-net down address=");
        print_ip(dhcp.lease.address);console_write(" gateway=");print_ip(dhcp.lease.router);
        console_write(" result=");console_write(block_error(outcome));
        console_write(" rx=");console_u64(received);console_write(" tx=");console_u64(sent);
        console_write(" echoes=");console_u64(probe.received_mask);
        console_write(" dns=");console_write(dns_status_text(dns.status));
        console_write(" answer=");print_ip(dns.address);
        console_write(" dns_sent=");console_u64(dns.sent);console_write(" ttl=");console_u64(dns.ttl);console_write("\n");
        if (ready) {
            console_write("IPv6 link-local=");print_ip6(ipv6.local.bytes);
            console_write(" global=");print_ip6(ipv6.global.bytes);
            console_write(" global_active=");console_write(ipv6.global.active ? "yes" : "no");
            console_write(" router_advertisements=");console_u64(ipv6.advertisements);console_write("\n");
            console_write("IPv6 forwarding to_tun=");console_u64(forwarded_to_tunnel);
            console_write(" from_tun=");console_u64(forwarded_from_tunnel);
            console_write(" echoes=");console_u64(ipv6.echos);console_write("\n");
        }
    } else { console_write("Usage: qnet up|static ADDRESS|down|ping ADDRESS|dns NAME [SERVER [PORT]]|mdns|radvd PREFIX|dhcp6\n"); }
    return true;
}
