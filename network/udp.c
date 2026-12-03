/* UDP queues for IPv4 and IPv6 with directed neighbor resolution. */
#include "udp.h"
#include "net_wire.h"
#include <string.h>

enum { UDP_SEND_MS=3000,UDP_ARP_MS=1000,UDP_NEIGHBOR_MS=30000 };
static struct udp_socket {
    uint64_t owner,handle,deadline,next_arp,learned;
    struct uos_udp_peer peer;
    unsigned char neighbor[6],hop[4];
    unsigned char target6[16],source6[16],hop6[16];
    bool sending,received,known,v6,extended;
    unsigned arp_sent;
    int64_t send_error;
    size_t tx_bytes,rx_bytes;
    unsigned char tx[UDP_DNS_BYTES],rx[UDP_DNS_BYTES];
} sockets[UDP_SOCKET_LIMIT];

static struct {
    bool online,routed,loopback;
    unsigned char mac[6],ip[4],gateway[4];
    uint32_t mask;
    unsigned next;
} link;
static struct uos_udp_stats counters;
static uint64_t next_handle;
static uint16_t next_port=49152;
static const unsigned char loop4[4]={127,0,0,1},loop6[16]={[15]=1};

void udp_enable_loopback(void) { link.loopback=link.online; }

static void put16(unsigned char *p,unsigned v) { p[0]=(unsigned char)(v>>8);p[1]=(unsigned char)v; }
static uint32_t address(const unsigned char p[4]) { return (uint32_t)net_be16(p)<<16|net_be16(p+2); }
static bool unicast_ip(const unsigned char *ip) { return ip[0] && ip[0]!=127 && ip[0]<224; }
static bool unicast_mac(const unsigned char *mac)
{
    static const unsigned char empty[6]={0};
    return mac && !(mac[0]&1) && !net_equal(mac,empty,6);
}
static bool on_link(const unsigned char *ip)
{
    uint32_t value=address(ip),subnet=address(link.ip)&link.mask,host=value&~link.mask;
    return unicast_ip(ip) && (value&link.mask)==subnet && host && host!=~link.mask;
}
static bool neighbor_valid(const struct udp_socket *s,uint64_t now)
{ return s->known && now-s->learned<UDP_NEIGHBOR_MS; }

static bool encode(const struct udp_packet *packet,void *output,size_t capacity,size_t *actual,size_t limit)
{
    if (!actual) { return false; }*actual=0;
    if (!packet || !output || !packet->local_ip || !packet->peer_ip || !unicast_mac(packet->local_mac) ||
        !unicast_ip(packet->local_ip) || !unicast_ip(packet->peer_ip) || net_equal(packet->local_ip,packet->peer_ip,4) ||
        packet->bytes>limit || (packet->bytes && !packet->payload)) { return false; }
    bool arp=!packet->peer_mac;
    if (!arp && (!unicast_mac(packet->peer_mac) || !packet->local_port || !packet->peer_port)) { return false; }
    size_t bytes=arp || 42+packet->bytes<60 ? 60 : 42+packet->bytes;
    if (capacity<bytes) { return false; }
    unsigned char *p=output;
    memset(p,0,bytes);
    if (arp) { memset(p,255,6); }else { memcpy(p,packet->peer_mac,6); }
    memcpy(p+6,packet->local_mac,6);
    if (arp) {
        put16(p+12,0x0806);
        unsigned char *a=p+14;
        put16(a,1);put16(a+2,0x0800);a[4]=6;a[5]=4;put16(a+6,1);
        memcpy(a+8,packet->local_mac,6);memcpy(a+14,packet->local_ip,4);memcpy(a+24,packet->peer_ip,4);
    } else {
        put16(p+12,0x0800);
        unsigned char *ip=p+14,*u=p+34;
        ip[0]=0x45;put16(ip+2,28+(unsigned)packet->bytes);put16(ip+6,0x4000);ip[8]=64;ip[9]=17;
        memcpy(ip+12,packet->local_ip,4);memcpy(ip+16,packet->peer_ip,4);
        put16(u,packet->local_port);put16(u+2,packet->peer_port);put16(u+4,8+(unsigned)packet->bytes);
        if (packet->bytes) { memcpy(u+8,packet->payload,packet->bytes); }
        unsigned sum=net_udp_checksum(ip,u,8+packet->bytes);
        put16(u+6,sum ? sum : 65535);put16(ip+10,net_checksum(ip,20,0));
    }
    *actual=bytes;return true;
}
bool udp_encode(const struct udp_packet *p,void *output,size_t capacity,size_t *actual)
{ return encode(p,output,capacity,actual,UOS_UDP_MAX_BYTES); }
bool udp_encode_extended(const struct udp_packet *p,void *output,size_t capacity,size_t *actual)
{ return encode(p,output,capacity,actual,UDP_DNS_BYTES); }

bool udp_link_up(const unsigned char mac[6],const unsigned char ip[4],const unsigned char mask[4])
{
    if (link.online || !unicast_mac(mac) || !ip || !mask) { return false; }
    uint32_t bits=address(mask),inverse=~bits;
    if (!bits || !inverse || (inverse&(inverse+1))) { return false; }
    memcpy(link.mac,mac,6);memcpy(link.ip,ip,4);link.mask=bits;
    if (!on_link(ip)) { return false; }
    counters=(struct uos_udp_stats){.session.generation=counters.session.generation+1};
    link.online=true;
    return true;
}
void udp_link_down(void)
{ memset(sockets,0,sizeof(sockets));memset(&link,0,sizeof(link)); }
bool udp_set_gateway(const unsigned char gateway[4])
{
    if (!link.online) { return false; }
    if (!gateway) { link.routed=false;memset(link.gateway,0,4);return true; }
    if (!on_link(gateway) || net_equal(gateway,link.ip,4)) { return false; }
    memcpy(link.gateway,gateway,4);link.routed=true;return true;
}

static struct udp_socket *find(uint64_t owner,uint64_t handle)
{
    if (!owner || !handle) { return NULL; }
    for (unsigned i=0;i<UDP_SOCKET_LIMIT;++i) {
        if (sockets[i].owner==owner && sockets[i].handle==handle) { return &sockets[i]; }
    }
    return NULL;
}
static bool port_used(uint16_t port)
{
    for (unsigned i=0;i<UDP_SOCKET_LIMIT;++i) {
        if (sockets[i].owner && sockets[i].peer.local_port==port) { return true; }
    }
    return false;
}
static int64_t open_slot(uint64_t owner,const struct uos_udp_peer *peer,struct udp_socket **chosen)
{
    struct udp_socket *slot=NULL;unsigned owned=0;
    for (unsigned i=0;i<UDP_SOCKET_LIMIT;++i) {
        if (sockets[i].owner==owner) { ++owned; }
        if (!sockets[i].owner && !slot) { slot=&sockets[i]; }
    }
    if (!slot || owned>=UDP_OWNER_LIMIT || next_handle==INT64_MAX) { return UOS_ENOSPC; }
    uint16_t local_port=peer->local_port;
    if (local_port && port_used(local_port)) { return UOS_EBUSY; }
    if (!local_port) {
        do {
            local_port=next_port;
            next_port=next_port==65535 ? 49152 : next_port+1;
        } while (port_used(local_port));
    }
    slot->owner=owner;slot->handle=++next_handle;slot->peer=*peer;slot->peer.local_port=local_port;
    *chosen=slot;
    return (int64_t)slot->handle;
}
int64_t udp_open(uint64_t owner,const struct uos_udp_peer *peer)
{
    if (!owner || !peer || !peer->port || (peer->local_port && peer->local_port<1024)) { return UOS_ERROR; }
    if (!link.online) { return UOS_ENETDOWN; }
    bool local=link.loopback && net_equal(peer->ipv4,loop4,4);
    if (!local && (!unicast_ip(peer->ipv4) || net_equal(peer->ipv4,link.ip,4))) { return UOS_EHOSTUNREACH; }
    bool direct=on_link(peer->ipv4);
    if (!local && !direct && !link.routed) { return UOS_EHOSTUNREACH; }
    struct udp_socket *slot;
    int64_t handle=open_slot(owner,peer,&slot);
    if (handle>0) { memcpy(slot->hop,direct ? peer->ipv4 : link.gateway,4); }
    return handle;
}
int64_t udp_open_dns(uint64_t owner,const struct uos_udp_peer *peer)
{
    int64_t handle=udp_open(owner,peer);
    if (handle>0) { find(owner,(uint64_t)handle)->extended=true; }
    return handle;
}
int64_t udp_open6(uint64_t owner,const struct uos_ipv6_peer *peer,const uint8_t *source,const uint8_t *hop)
{
    if (!owner || !peer || !peer->port || (peer->local_port && peer->local_port<1024) || !source || !hop) { return UOS_ERROR; }
    if (!link.online) { return UOS_ENETDOWN; }
    const struct uos_udp_peer ports={.port=peer->port,.local_port=peer->local_port};
    struct udp_socket *slot;
    int64_t handle=open_slot(owner,&ports,&slot);
    if (handle>0) {
        slot->v6=true;memcpy(slot->source6,source,16);memcpy(slot->target6,peer->address,16);memcpy(slot->hop6,hop,16);
    }
    return handle;
}
int64_t udp_send(uint64_t owner,uint64_t handle,const void *payload,size_t bytes,uint64_t now)
{
    if (!link.online) { return UOS_ENETDOWN; }
    struct udp_socket *s=find(owner,handle);
    if (!s) { return UOS_EBADF; }
    if (bytes>(s->extended ? UDP_DNS_BYTES : UOS_UDP_MAX_BYTES) || (bytes && !payload)) { return UOS_EMSGSIZE; }
    if (s->sending) { return UOS_EAGAIN; }
    if (s->send_error) { int64_t error=s->send_error;s->send_error=0;return error; }
    if (bytes) { memcpy(s->tx,payload,bytes); }
    s->tx_bytes=bytes;s->sending=true;s->deadline=now+UDP_SEND_MS;s->next_arp=now;s->arp_sent=0;
    return (int64_t)bytes;
}
int64_t udp_recv(uint64_t owner,uint64_t handle,void *buffer,size_t capacity)
{
    if (!link.online) { return UOS_ENETDOWN; }
    struct udp_socket *s=find(owner,handle);
    if (!s) { return UOS_EBADF; }
    if (s->received) {
        if (capacity<s->rx_bytes || (s->rx_bytes && !buffer)) { return UOS_EMSGSIZE; }
        size_t bytes=s->rx_bytes;
        if (bytes) { memcpy(buffer,s->rx,bytes);memset(s->rx,0,bytes); }
        s->received=false;s->rx_bytes=0;return (int64_t)bytes;
    }
    int64_t error=s->send_error;s->send_error=0;return error ? error : UOS_EAGAIN;
}
int64_t udp_close(uint64_t owner,uint64_t handle)
{
    struct udp_socket *s=find(owner,handle);
    if (!s) { return UOS_EBADF; }
    memset(s,0,sizeof(*s));return 0;
}
unsigned udp_ready(uint64_t owner,uint64_t handle)
{
    const struct udp_socket *s=find(owner,handle);
    if (!link.online || !s) { return UOS_EVENT_HANGUP; }
    unsigned ready=s->received ? UOS_EVENT_READ : 0;
    if (s->send_error) { return ready|UOS_EVENT_ERROR; }
    return !s->sending ? ready|UOS_EVENT_WRITE : ready;
}
void udp_close_owner(uint64_t owner)
{
    if (!owner) { return; }
    for (unsigned i=0;i<UDP_SOCKET_LIMIT;++i) {
        if (sockets[i].owner==owner) { memset(&sockets[i],0,sizeof(sockets[i])); }
    }
}
unsigned udp_open_count(void)
{
    unsigned count=0;
    for (unsigned i=0;i<UDP_SOCKET_LIMIT;++i) { count+=sockets[i].owner!=0; }
    return count;
}
void udp_stats(struct uos_udp_stats *out)
{
    *out=counters;
    out->session.limit=UDP_SOCKET_LIMIT;
    out->session.used=udp_open_count();
    out->session.online=link.online;
    if (link.online) {
        memcpy(out->session.ipv4,link.ip,4);
        out->session.prefix=net_ipv4_prefix(link.mask);
    }
}
int64_t udp_socket_info(uint64_t owner,uint64_t handle,struct uos_socket_info *out)
{
    const struct udp_socket *s=find(owner,handle);
    if (!s) { return UOS_EBADF; }
    *out=(struct uos_socket_info){.version=UOS_SOCKET_INFO_VERSION,.state=UOS_SOCKET_DATAGRAM,
        .ready=udp_ready(owner,handle),.error=s->send_error,
        .tx_bytes=(uint32_t)s->tx_bytes,.rx_bytes=(uint32_t)s->rx_bytes,
        .local_port=s->peer.local_port,.peer_port=s->peer.port};
    if (s->sending) { out->flags|=UOS_SOCKET_TX_PENDING; }
    if (s->received) { out->flags|=UOS_SOCKET_RX_PENDING; }
    memcpy(out->peer_ip,s->peer.ipv4,4);
    return 0;
}

static void receive_arp(const unsigned char *p,uint64_t now)
{
    const unsigned char *a=p+14;
    if (net_be16(a)!=1 || net_be16(a+2)!=0x0800 || a[4]!=6 || a[5]!=4 || net_be16(a+6)!=2 ||
        !net_equal(a+8,p+6,6) || !net_equal(a+18,link.mac,6) || !net_equal(a+24,link.ip,4)) { return; }
    for (unsigned i=0;i<UDP_SOCKET_LIMIT;++i) {
        struct udp_socket *s=&sockets[i];
        if (!s->v6 && s->sending && s->arp_sent && (int64_t)(now-s->deadline)<0 && !neighbor_valid(s,now) && net_equal(a+14,s->hop,4)) {
            memcpy(s->neighbor,a+8,6);s->learned=now;s->known=true;
        }
    }
}
static void receive_payload(struct udp_socket *s,const unsigned char *data,size_t bytes)
{
    if (bytes>(s->extended ? UDP_DNS_BYTES : UOS_UDP_MAX_BYTES)) { return; }
    if (s->received) { ++counters.full_drops;return; }
    s->rx_bytes=bytes;memcpy(s->rx,data,bytes);s->received=true;
    ++counters.datagrams_rx;counters.bytes_rx+=s->rx_bytes;
}
void udp_receive(const void *frame,size_t bytes,uint64_t now)
{
    const unsigned char *p=frame;
    if (!link.online || !p || bytes<42 || bytes>1514 || !net_equal(p,link.mac,6) || !unicast_mac(p+6) || net_equal(p+6,link.mac,6)) { return; }
    unsigned type=net_be16(p+12);
    if (type==0x0806) { receive_arp(p,now);return; }
    const unsigned char *ip=p+14,*u=p+34;unsigned total=net_be16(ip+2);
    if (type!=0x0800 || ip[0]!=0x45 || total<28 || total>28+UDP_DNS_BYTES || total>bytes-14 ||
        (net_be16(ip+6)&~0x4000u) || !ip[8] || ip[9]!=17 || !net_equal(ip+16,link.ip,4) || net_checksum(ip,20,0) ||
        net_be16(u+4)!=total-20 || (net_be16(u+6) && net_udp_checksum(ip,u,total-20))) { return; }
    unsigned source=net_be16(u),dest=net_be16(u+2);
    for (unsigned i=0;i<UDP_SOCKET_LIMIT;++i) {
        struct udp_socket *s=&sockets[i];
        if (!s->owner || s->v6 || s->peer.local_port!=dest || s->peer.port!=source || !net_equal(s->peer.ipv4,ip+12,4)) { continue; }
        if (neighbor_valid(s,now) && !net_equal(s->neighbor,p+6,6)) { return; }
        receive_payload(s,u+8,total-28);
        return;
    }
}
void udp_receive6(const uint8_t *mac,const uint8_t *from,const uint8_t *to,const void *packet,size_t bytes,uint64_t now)
{
    const uint8_t *u=packet;
    if (!link.online || bytes<8 || bytes>8+UOS_UDP_MAX_BYTES || net_be16(u+4)!=bytes || !net_be16(u+6)) { return; }
    for (unsigned i=0;i<UDP_SOCKET_LIMIT;++i) {
        struct udp_socket *s=&sockets[i];
        if (s->owner && s->v6 && s->peer.local_port==net_be16(u+2) && s->peer.port==net_be16(u) &&
            net_equal(s->source6,to,16) && net_equal(s->target6,from,16) &&
            (!neighbor_valid(s,now) || net_equal(s->neighbor,mac,6))) { receive_payload(s,u+8,bytes-8);return; }
    }
}
void udp_neighbor6(const uint8_t *ip,const uint8_t *mac,uint64_t now)
{
    if (!unicast_mac(mac)) { return; }
    for (unsigned i=0;i<UDP_SOCKET_LIMIT;++i) {
        struct udp_socket *s=&sockets[i];
        if (s->owner && s->v6 && net_equal(ip,s->hop6,16)) {
            memcpy(s->neighbor,mac,6);s->known=true;s->learned=now;
        }
    }
}
static void sent(struct udp_socket *s,int64_t error)
{
    memset(s->tx,0,s->tx_bytes);s->tx_bytes=0;s->sending=false;s->send_error=error;
}
static bool send_loop(struct udp_socket *source,bool v6)
{
    const unsigned char *address=v6 ? loop6 : loop4;
    size_t width=v6 ? 16 : 4;
    if (!link.loopback || !net_equal(v6 ? source->target6 : source->peer.ipv4,address,width)) { return false; }
    for (unsigned i=0;i<UDP_SOCKET_LIMIT;++i) {
        struct udp_socket *target=&sockets[i];
        if (target->owner && target->v6==v6 && target->peer.local_port==source->peer.port &&
            target->peer.port==source->peer.local_port && net_equal(v6 ? target->target6 : target->peer.ipv4,address,width)) {
            receive_payload(target,source->tx,source->tx_bytes);break;
        }
    }
    ++counters.datagrams_tx;counters.bytes_tx+=source->tx_bytes;sent(source,0);return true;
}
static enum block_result service_family(udp_transmit transmit,void *context,uint64_t now,bool v6)
{
    if (!link.online || !transmit) { return BLOCK_NOT_READY; }
    for (unsigned i=0;i<UDP_SOCKET_LIMIT;++i) {
        unsigned index=(link.next+i)%UDP_SOCKET_LIMIT;
        struct udp_socket *s=&sockets[index];
        if (!s->sending || s->v6!=v6) { continue; }
        if (send_loop(s,v6)) { link.next=(index+1)%UDP_SOCKET_LIMIT;return BLOCK_OK; }
        bool known=neighbor_valid(s,now);
        if ((int64_t)(now-s->deadline)>=0) {
            if (known) { ++counters.timeouts; } else { ++counters.arp_failures; }
            sent(s,known ? UOS_ETIMEDOUT : UOS_EHOSTUNREACH);
            continue;
        }
        if (!known && (s->arp_sent>=3 || (int64_t)(now-s->next_arp)<0)) { continue; }
        const unsigned char *target=v6 ? (known ? s->target6 : s->hop6) : (known ? s->peer.ipv4 : s->hop);
        const struct udp_packet packet={link.mac,v6 ? s->source6 : link.ip,known ? s->neighbor : NULL,target,
            s->peer.local_port,s->peer.port,s->tx,s->tx_bytes};
        link.next=(index+1)%UDP_SOCKET_LIMIT;
        enum block_result r=transmit(context,&packet);
        if (r==BLOCK_NOT_READY) { return BLOCK_OK; }
        if (r!=BLOCK_OK) { return r; }
        if (known) {
            ++counters.datagrams_tx;counters.bytes_tx+=s->tx_bytes;sent(s,0);
        } else {
            ++counters.arp_requests;++s->arp_sent;s->next_arp=now+UDP_ARP_MS;
        }
        return BLOCK_OK;
    }
    return BLOCK_OK;
}
enum block_result udp_service(udp_transmit tx,void *context,uint64_t now)
{ return service_family(tx,context,now,false); }
enum block_result udp_service6(udp_transmit tx,void *context,uint64_t now)
{ return service_family(tx,context,now,true); }
