/* QEMU transitional VirtIO PCI block and Ethernet queues. */
#include "virtio_pci.h"
#include "platform_boot.h"
#include "crypto.h"
#include "ethernet_ipv4.h"
#include "tcp.h"
#include "udp.h"
#include <string.h>

enum { PCI_ADDRESS=0xcf8,PCI_DATA=0xcfc,QUEUE_MAX=256,ITEM_BYTES=512,
       FEATURES=4,QUEUE_PFN=8,QUEUE_SIZE=12,QUEUE_SELECT=14,NOTIFY=16,STATUS=18,
       INTERRUPT_STATUS=19,CONFIG=20,DESC_NEXT=1,DESC_WRITE=2,
       NET_HEADER=10,NET_FRAME=1514,NET_MAC=1u<<5,NET_RX_SLOTS=8,NET_TX_SLOTS=8,
       BLOCK_READ=0,BLOCK_WRITE=1,BLOCK_FLUSH=4,FEATURE_RO=1u<<5,FEATURE_FLUSH=1u<<9 };
struct descriptor { uint64_t address;uint32_t length;uint16_t flags,next; };
struct used_item { uint32_t descriptor,length; };
struct request { uint32_t type,priority;uint64_t sector; };
struct queue {
    _Alignas(4096) unsigned char ring[12288];
    struct descriptor *descriptors;
    volatile uint16_t *available,*used;
    const volatile struct used_item *items;
    uint16_t size,head,tail;
};
static struct queue storage,receive,transmit;
static _Alignas(16) struct request request;
static _Alignas(16) unsigned char bounce[ITEM_BYTES];
static volatile uint8_t completion;
static uint16_t io,net_io;
static uint32_t block_bdf,net_bdf;
static bool ready,net_ready;
static struct ethernet_ipv4 ipv4;
static unsigned char mac[6];
static unsigned char rx_bufs[NET_RX_SLOTS][NET_HEADER+NET_FRAME];
static unsigned char tx_bufs[NET_TX_SLOTS][NET_HEADER+NET_FRAME];
static bool tx_busy[NET_TX_SLOTS];
static unsigned tx_inflight;

#define PORT_ACCESS(suffix,type,reg) \
    static type in##suffix(uint16_t port) \
    { type value;__asm__ volatile("in" #suffix " %1,%0":"=a"(value):"Nd"(port));return value; } \
    static void out##suffix(uint16_t port,type value) \
    { __asm__ volatile("out" #suffix " %0,%1"::"a"(value),"Nd"(port):"memory"); }
PORT_ACCESS(b,uint8_t,al)
PORT_ACCESS(w,uint16_t,ax)
PORT_ACCESS(l,uint32_t,eax)
#undef PORT_ACCESS

static uint32_t pci_probe(uint16_t device)
{
    /* The QEMU PC fixture places both devices on root bus zero. */
    for (unsigned slot=0;slot<32;++slot) {
        for (unsigned fn=0;fn<8;++fn) {
            uint32_t address=UINT32_C(0x80000000)|(slot<<11)|(fn<<8);
            outl(PCI_ADDRESS,address);
            if (inl(PCI_DATA)==((uint32_t)device<<16|0x1af4)) { return address; }
        }
    }
    return 0;
}

static uint16_t pci_io(uint16_t device,uint32_t *binding)
{
    uint32_t address=pci_probe(device);
    if (!address) { return 0; }
    outl(PCI_ADDRESS,address|0x10);
    uint32_t bar=inl(PCI_DATA);
    if (!(bar&1) || (bar&~3u)>0xffe0 || (bar&~3u)<0x100) { return 0; }
    outl(PCI_ADDRESS,address|4);
    outw(PCI_DATA,inw(PCI_DATA)|0x405); /* I/O, bus mastering, disable INTx. */
    *binding=address;
    return (uint16_t)(bar&~3u);
}

void x86_pci_inventory(void (*emit)(const char *))
{
    for (unsigned bdf=0;bdf<256;++bdf) {
        uint32_t address=UINT32_C(0x80000000)|(bdf<<8);
        outl(PCI_ADDRESS,address);
        uint32_t id=inl(PCI_DATA);
        if ((id&0xffff)==0xffff) { continue; }
        const char *driver=ready && address==block_bdf ? "virtio-blk" :
            net_ready && address==net_bdf ? "virtio-net" : NULL;
        platform_device_report(emit,"pci",bdf,id&0xffff,id>>16,driver);
    }
}

static bool queue_setup(struct queue *queue,uint16_t port,unsigned number,unsigned min_slots)
{
    memset(queue,0,sizeof(*queue));
    outw(port+QUEUE_SELECT,(uint16_t)number);
    unsigned count=inw(port+QUEUE_SIZE);
    if (count<min_slots || count>QUEUE_MAX || (count&(count-1)) || inl(port+QUEUE_PFN)) { return false; }
    size_t descriptor_bytes=count*sizeof(struct descriptor);
    size_t used_offset=(descriptor_bytes+6+count*2+4095)&~(size_t)4095;
    queue->size=(uint16_t)count;
    queue->descriptors=(void *)queue->ring;
    queue->available=(void *)(queue->ring+descriptor_bytes);
    queue->used=(void *)(queue->ring+used_offset);
    queue->items=(const void *)(queue->ring+used_offset+4);
    queue->available[0]=1; /* No interrupt needed for polling. */
    outl(port+QUEUE_PFN,(uint32_t)((uintptr_t)queue->ring>>12));
    return true;
}

static void submit_desc(struct queue *queue,uint16_t port,unsigned number,uint16_t id)
{
    queue->available[2+queue->head%queue->size]=id;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    queue->available[1]=++queue->head;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    outw(port+NOTIFY,(uint16_t)number);
}

static bool take(struct queue *queue,struct used_item *item)
{
    if (queue->used[1]==queue->tail) { return false; }
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    *item=queue->items[queue->tail++%queue->size];
    return true;
}

static enum block_result block_request(unsigned kind,uint64_t lba,void *out,const void *in)
{
    if (!ready) { return BLOCK_NOT_READY; }
    struct descriptor *descriptors=storage.descriptors;
    request=(struct request){.type=kind,.sector=lba};
    completion=UINT8_MAX;
    descriptors[0]=(struct descriptor){(uintptr_t)&request,sizeof(request),DESC_NEXT,1};
    unsigned status=1;
    if (kind!=BLOCK_FLUSH) {
        if (in) { memcpy(bounce,in,sizeof(bounce)); }
        descriptors[1]=(struct descriptor){(uintptr_t)bounce,sizeof(bounce),DESC_NEXT|(out ? DESC_WRITE : 0),2};
        status=2;
    }
    descriptors[status]=(struct descriptor){(uintptr_t)&completion,1,DESC_WRITE,0};
    submit_desc(&storage,io,0,0);
    for (unsigned poll=0;poll<10000000;++poll) {
        struct used_item item;
        if (take(&storage,&item)) {
            (void)inb(io+INTERRUPT_STATUS);
            /* Legacy accepting devices have differed on used length reporting. */
            if (completion!=0 || item.descriptor) { return BLOCK_IO; }
            if (out) { memcpy(out,bounce,sizeof(bounce)); }
            return BLOCK_OK;
        }
        __asm__ volatile("pause");
    }
    ready=false;
    outb(io+STATUS,0);
    return BLOCK_TIMEOUT;
}

static enum block_result read_sector(void *unused,uint64_t lba,unsigned char *out)
{ (void)unused;return block_request(BLOCK_READ,lba,out,NULL); }

static enum block_result write_sector(void *unused,uint64_t lba,const unsigned char *in)
{ (void)unused;return block_request(BLOCK_WRITE,lba,NULL,in); }

static enum block_result flush_block(void *unused)
{ (void)unused;return block_request(BLOCK_FLUSH,0,NULL,NULL); }

bool x86_virtio_blk_attach(struct block_device *device)
{
    if (!device || ready || !(io=pci_io(0x1001,&block_bdf))) { return false; }
    outb(io+STATUS,0);
    outb(io+STATUS,1);
    outb(io+STATUS,3);
    unsigned offered=inl(io);
    bool writable=!(offered&FEATURE_RO) && (offered&FEATURE_FLUSH);
    outl(io+FEATURES,offered&(FEATURE_RO|FEATURE_FLUSH));
    if (!queue_setup(&storage,io,0,3)) {
        outb(io+STATUS,0x83);
        return false;
    }
    uint64_t sectors=(uint64_t)inl(io+CONFIG+4)<<32|inl(io+CONFIG);
    if (!sectors) { outb(io+STATUS,0x83);return false; }
    outb(io+STATUS,7);
    *device=(struct block_device){.name="VirtIO PCI block",.sectors=sectors,.capacity_known=true,.read=read_sector,
        .write=writable ? write_sector : NULL,.flush=writable ? flush_block : NULL};
    ready=true;
    return true;
}

void x86_virtio_net_stop(void)
{
    if (!net_io && !net_ready) { return; }
    net_ready=false;
    tx_inflight=0;
    memset(tx_busy,0,sizeof(tx_busy));
    udp_link_down();
    tcp_link_down();
    if (net_io) { outb(net_io+STATUS,0); }
}

static int net_alloc_tx(void)
{
    if (!net_ready || tx_inflight>=NET_TX_SLOTS) { return -1; }
    for (unsigned i=0;i<NET_TX_SLOTS;++i) {
        if (!tx_busy[i]) { return (int)i; }
    }
    return -1;
}

static void net_submit_tx(unsigned slot,size_t frame_bytes)
{
    memset(tx_bufs[slot],0,NET_HEADER);
    transmit.descriptors[slot]=(struct descriptor){
        (uintptr_t)tx_bufs[slot],(unsigned)(frame_bytes+NET_HEADER),0,0};
    tx_busy[slot]=true;
    ++tx_inflight;
    submit_desc(&transmit,net_io,1,(uint16_t)slot);
}

static enum block_result transmit_udp(void *context,const struct udp_packet *packet)
{
    bool *sent=context;
    int slot=net_alloc_tx();
    if (slot<0) { return BLOCK_NOT_READY; }
    size_t bytes;
    if (!udp_encode(packet,tx_bufs[slot]+NET_HEADER,NET_FRAME,&bytes)) { return BLOCK_ARGUMENT; }
    net_submit_tx((unsigned)slot,bytes);
    if (sent) { *sent=true; }
    return BLOCK_OK;
}

static enum block_result transmit_tcp(void *context,const struct tcp_packet *packet)
{
    bool *sent=context;
    int slot=net_alloc_tx();
    if (slot<0) { return BLOCK_NOT_READY; }
    size_t bytes;
    if (!tcp_encode(packet,tx_bufs[slot]+NET_HEADER,NET_FRAME,&bytes)) { return BLOCK_ARGUMENT; }
    net_submit_tx((unsigned)slot,bytes);
    if (sent) { *sent=true; }
    return BLOCK_OK;
}

bool x86_virtio_net_start(void)
{
    static const unsigned char address[]={192,0,2,2};
    net_io=pci_io(0x1000,&net_bdf);
    if (!net_io) { return false; }
    outb(net_io+STATUS,0);
    outb(net_io+STATUS,1);
    outb(net_io+STATUS,3);
    if (!(inl(net_io)&NET_MAC) || !ethernet_ipv4_configure(&ipv4,address,24)) { x86_virtio_net_stop();return false; }
    outl(net_io+FEATURES,NET_MAC);
    if (!queue_setup(&receive,net_io,0,NET_RX_SLOTS) || !queue_setup(&transmit,net_io,1,NET_TX_SLOTS)) {
        x86_virtio_net_stop();
        return false;
    }
    for (unsigned i=0;i<sizeof(mac);++i) { mac[i]=inb(net_io+CONFIG+i); }
    if ((mac[0]&1) || !(mac[0]|mac[1]|mac[2]|mac[3]|mac[4]|mac[5])) { x86_virtio_net_stop();return false; }

    uint32_t lo=0,hi=0;
    __asm__ volatile("rdtsc":"=a"(lo),"=d"(hi));
    unsigned char secret[32];
    struct sha256 hash;
    sha256_init(&hash);
    sha256_update(&hash,mac,sizeof(mac));
    sha256_update(&hash,&lo,sizeof(lo));
    sha256_update(&hash,&hi,sizeof(hi));
    sha256_final(&hash,secret);
    crypto_wipe(&hash,sizeof(hash));

    bool links=udp_link_up(mac,ipv4.address,ipv4.mask) && tcp_link_up(mac,ipv4.address,ipv4.mask,secret);
    crypto_wipe(secret,sizeof(secret));
    if (!links) { x86_virtio_net_stop();return false; }
    udp_enable_loopback();
    tcp_enable_loopback();

    tx_inflight=0;
    memset(tx_busy,0,sizeof(tx_busy));
    outb(net_io+STATUS,7);
    for (unsigned i=0;i<NET_RX_SLOTS;++i) {
        receive.descriptors[i]=(struct descriptor){(uintptr_t)rx_bufs[i],sizeof(rx_bufs[i]),DESC_WRITE,0};
        receive.available[2+receive.head%receive.size]=(uint16_t)i;
        ++receive.head;
    }
    __atomic_thread_fence(__ATOMIC_RELEASE);
    receive.available[1]=receive.head;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    outw(net_io+NOTIFY,0);
    net_ready=true;
    return true;
}

void x86_virtio_net_poll(uint64_t now_ms)
{
    if (!net_ready) { return; }
    struct used_item item;
    while (take(&transmit,&item)) {
        if (item.descriptor>=NET_TX_SLOTS || !tx_busy[item.descriptor] || item.length) {
            x86_virtio_net_stop();
            return;
        }
        tx_busy[item.descriptor]=false;
        if (tx_inflight) { --tx_inflight; }
    }
    for (unsigned step=0;step<NET_RX_SLOTS && net_ready;++step) {
        if (!take(&receive,&item)) { break; }
        uint32_t id=item.descriptor;
        if (id>=NET_RX_SLOTS || item.length>sizeof(rx_bufs[0])) {
            x86_virtio_net_stop();
            return;
        }
        if (item.length>NET_HEADER) {
            const unsigned char *frame=rx_bufs[id]+NET_HEADER;
            size_t frame_bytes=item.length-NET_HEADER;
            udp_receive(frame,frame_bytes,now_ms);
            tcp_receive(frame,frame_bytes);
            int slot=net_alloc_tx();
            if (slot>=0) {
                size_t reply_bytes=ethernet_ipv4_reply(&ipv4,mac,frame,frame_bytes,
                                                       tx_bufs[slot]+NET_HEADER,NET_FRAME);
                if (reply_bytes) { net_submit_tx((unsigned)slot,reply_bytes); }
            }
        }
        submit_desc(&receive,net_io,0,(uint16_t)id);
    }
    for (unsigned i=0;i<NET_TX_SLOTS && net_ready && tx_inflight<NET_TX_SLOTS;++i) {
        bool sent=false;
        (void)tcp_service(transmit_tcp,&sent,now_ms);
        if (!sent) { break; }
    }
    for (unsigned i=0;i<NET_TX_SLOTS && net_ready && tx_inflight<NET_TX_SLOTS;++i) {
        bool sent=false;
        (void)udp_service(transmit_udp,&sent,now_ms);
        if (!sent) { break; }
    }
}
