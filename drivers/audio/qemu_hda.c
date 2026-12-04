/* Polled Intel HD Audio playback on QEMU virt, with a cycling BDL. */
#include "qemu_pci.h"
#include "qemu_peripherals.h"
#include "console.h"
#include "cpu.h"
#include "memory.h"
#include "mmu.h"
#include "pcm_mix.h"
#include "resources.h"
#include <string.h>

enum { BAR=0x10020000,APERTURE=0x4000,PERIODS=4,PERIOD_FRAMES=1024,
       PERIOD_BYTES=PERIOD_FRAMES*4,DMA_PAGES=PERIODS+1,FORMAT=0x11,PCM_FIFO_BYTES=32768 };
struct bdl { uint64_t address;uint32_t bytes,flags; };
static struct {
    struct qemu_pci pci;
    uint64_t dma;
    unsigned ticket,stream;
    const char *stage;
    bool streaming;
    unsigned next,head,used;
    uint64_t periods,underruns;
    unsigned char fifo[PCM_FIFO_BYTES];
} hda;

static uint32_t r32(unsigned offset) { return *(volatile uint32_t *)(uintptr_t)(BAR+offset); }
static uint16_t r16(unsigned offset) { return *(volatile uint16_t *)(uintptr_t)(BAR+offset); }
static uint8_t r8(unsigned offset) { return *(volatile uint8_t *)(uintptr_t)(BAR+offset); }
static void w32(unsigned offset,uint32_t value) { *(volatile uint32_t *)(uintptr_t)(BAR+offset)=value; }
static void w16(unsigned offset,uint16_t value) { *(volatile uint16_t *)(uintptr_t)(BAR+offset)=value; }
static void w8(unsigned offset,uint8_t value) { *(volatile uint8_t *)(uintptr_t)(BAR+offset)=value; }
static void fence(void) { __asm__ volatile("dsb sy" ::: "memory"); }

static bool wait_mask(unsigned reg,unsigned mask,unsigned want)
{
    uint64_t first=timer_ticks(),limit=timer_frequency()/4;
    do {
        if ((r32(reg)&mask)==want) { return true; }
    } while (timer_ticks()-first<limit);
    return false;
}

static bool verb(unsigned codec,unsigned node,unsigned command,uint32_t *response)
{
    if (!wait_mask(0x68,1,0)) { return false; }
    w16(0x68,2);w32(0x60,codec<<28|node<<20|command);w16(0x68,1);
    if (!wait_mask(0x68,3,2)) { return false; }
    *response=r32(0x64);w16(0x68,2);return true;
}

static bool configure_codec(unsigned codec)
{
    hda.stage="codec root";
    uint32_t reply;
    if (!verb(codec,0,0xf0004,&reply)) { return false; }
    unsigned node=(reply>>16)&255,count=reply&255;
    unsigned group=0;
    for (unsigned i=0;i<count && node+i<128;++i) {
        if (verb(codec,node+i,0xf0005,&reply) && (reply&255)==1) { group=node+i;break; }
    }
    if (!group || !verb(codec,group,0xf0004,&reply)) { return false; }
    hda.stage="codec widgets";
    node=(reply>>16)&255;count=reply&255;
    unsigned dac=0,pin=0,amp=0;
    for (unsigned i=0;i<count && node+i<128;++i) {
        if (!verb(codec,node+i,0xf0009,&reply)) { return false; }
        if (!(reply>>20&15) && (reply&1)) { dac=node+i;amp=reply; }
        if ((reply>>20&15)==4 && verb(codec,node+i,0xf000c,&reply) && (reply&16)) { pin=node+i; }
    }
    if (!dac || !pin || !verb(codec,pin,0xf000e,&reply) || (reply&128) || !(reply&127)) { return false; }
    hda.stage="codec routing";
    unsigned connections=reply&127,index=0;
    for (;index<connections;index+=4) {
        if (!verb(codec,pin,0xf0200|index,&reply)) { return false; }
        unsigned i=0;
        while (i<4 && index+i<connections && ((reply>>(8*i))&255)!=dac) { ++i; }
        if (i<4 && index+i<connections) { index+=i;break; }
    }
    if (index>=connections) { return false; }
    hda.stage="codec verbs";
    if ((amp&4) && (!verb(codec,amp&8 ? dac : group,0xf0012,&reply) ||
                    !verb(codec,dac,0x3b000|(reply&127),&reply))) { return false; }
    return verb(codec,pin,0x70100|index,&reply) && verb(codec,pin,0x70740,&reply) &&
        verb(codec,dac,0x70610,&reply) && verb(codec,dac,0x20000|FORMAT,&reply);
}

static bool stop(void)
{
    hda.streaming=false;
    if (hda.pci.mmio) {
        if (hda.stream) {
            w8(hda.stream,0);fence();
            if (!wait_mask(hda.stream,2,0)) { return false; }
        }
        w32(8,0);fence();
        if (!wait_mask(8,1,0) || !qemu_pci_close(&hda.pci)) { return false; }
    }
    if (hda.ticket && !resource_release(hda.ticket)) { return false; }
    if (hda.dma && !page_free_run(hda.dma,DMA_PAGES)) { return false; }
    hda.dma=0;hda.ticket=hda.stream=hda.used=hda.head=0;return true;
}

static bool start(uintptr_t dtb)
{
    uintptr_t config;
    hda.stage="PCI setup";
    if (!mmu_enabled() || !timer_frequency() || hda.pci.ticket ||
        !qemu_pci_find(dtb,0x040300,&config) || !qemu_pci_open(&hda.pci,"qemu-hda",config,BAR,APERTURE)) { return false; }
    w32(8,0);fence();
    hda.stage="reset assertion";
    if (!wait_mask(8,1,0)) { return false; }
    w32(8,1);fence();
    hda.stage="reset release";
    if (!wait_mask(8,1,1)) { return false; }
    uint64_t origin=timer_ticks(),limit=timer_frequency()/4;
    unsigned codecs;
    do { codecs=r16(0x0e)&0x7fff; } while (!codecs && timer_ticks()-origin<limit);
    hda.stage="codec presence";
    if (!codecs) { return false; }
    unsigned caps=r16(0),input=(caps>>8)&15;
    hda.stage="output stream";
    if (!(caps>>12) || !configure_codec((unsigned)__builtin_ctz(codecs))) { return false; }
    hda.stage="DMA allocation";
    if (!page_pool_alloc(PAGE_POOL_DMA,DMA_PAGES,(struct memory_range){0,PMM_ADDRESS_LIMIT},&hda.dma)) { return false; }
    const struct resource_range range={RESOURCE_DMA_MEMORY,0,hda.dma,DMA_PAGES*PAGE_SIZE};
    hda.ticket=mmu_dma_buffer(hda.dma,DMA_PAGES*PAGE_SIZE) ? resource_acquire("qemu-hda-dma",&range,1) : 0;
    if (!hda.ticket) { return false; }
    hda.stream=0x80+input*0x20;
    return true;
}

static void fill(struct pcm_mix *m,unsigned index)
{
    int16_t *buffer=(void *)(uintptr_t)(hda.dma+(index+1)*PAGE_SIZE);
    pcm_render(m,buffer,PERIOD_FRAMES);fence();
}

static bool start_ring(void)
{
    unsigned stream=hda.stream;
    struct bdl *list=(void *)(uintptr_t)hda.dma;
    for (unsigned i=0;i<PERIODS;++i) { list[i]=(struct bdl){hda.dma+(i+1)*PAGE_SIZE,PERIOD_BYTES,1}; }
    memset((void *)(uintptr_t)(hda.dma+PAGE_SIZE),0,PERIODS*PERIOD_BYTES);
    w8(stream,1);fence();
    if (!wait_mask(stream,1,1)) { return false; }
    w8(stream,0);fence();
    if (!wait_mask(stream,1,0)) { return false; }
    w8(stream+3,0x1c);w32(stream+8,PERIODS*PERIOD_BYTES);w16(stream+12,PERIODS-1);
    w16(stream+18,FORMAT);w32(stream+24,(uint32_t)hda.dma);w32(stream+28,(uint32_t)(hda.dma>>32));
    return true;
}

static bool play(void)
{
    unsigned stream=hda.stream;
    enum { FRAMES=PCM_RATE/2,PLAY_PERIODS=(FRAMES+PERIOD_FRAMES-1)/PERIOD_FRAMES };
    struct pcm_mix mix={0};
    if (!pcm_add_tone(&mix,440,FRAMES,800,3200,20000,8192) ||
        !pcm_add_tone(&mix,659,FRAMES,1600,3600,16000,24576) || !start_ring()) { return false; }
    for (unsigned i=0;i<PERIODS;++i) { fill(&mix,i); }
    w32(stream,(1u<<20)|2);fence();
    uint64_t first=timer_ticks(),limit=3*timer_frequency();
    unsigned completed=0,previous=0;
    while (completed<PLAY_PERIODS) {
        if ((r8(stream+3)&0x18) || timer_ticks()-first>=limit) { return false; }
        unsigned current=r32(stream+4)/PERIOD_BYTES;
        if (current>=PERIODS) { return false; }
        while (current!=previous) {
            fill(&mix,previous);previous=(previous+1)%PERIODS;++completed;
        }
    }
    return true;
}

bool qemu_audio_streaming(void) { return hda.streaming; }
size_t qemu_audio_room(void) { return hda.streaming ? sizeof(hda.fifo)-hda.used : 0; }
bool qemu_audio_write(const void *data,size_t bytes)
{
    if (!hda.streaming || bytes%4 || bytes>qemu_audio_room()) { return false; }
    const unsigned char *src=data;
    unsigned tail=(hda.head+hda.used)%PCM_FIFO_BYTES;
    for (size_t i=0;i<bytes;++i) { hda.fifo[(tail+i)%PCM_FIFO_BYTES]=src[i]; }
    hda.used+=(unsigned)bytes;return true;
}
void qemu_audio_service(void)
{
    if (!hda.streaming) { return; }
    unsigned current=r32(hda.stream+4)/PERIOD_BYTES;
    if ((r8(hda.stream+3)&0x18) || current>=PERIODS) { (void)stop();return; }
    while (hda.next!=current) {
        unsigned count=hda.used<PERIOD_BYTES ? hda.used : PERIOD_BYTES;
        unsigned char *out=(void *)(uintptr_t)(hda.dma+(hda.next+1)*PAGE_SIZE);
        for (unsigned i=0;i<count;++i) { out[i]=hda.fifo[(hda.head+i)%PCM_FIFO_BYTES]; }
        memset(out+count,0,PERIOD_BYTES-count);fence();
        hda.head=(hda.head+count)%PCM_FIFO_BYTES;hda.used-=count;
        ++hda.periods;hda.underruns+=count<PERIOD_BYTES;hda.next=(hda.next+1)%PERIODS;
    }
}

bool qemu_audio_command(const char *line,uintptr_t dtb)
{
    if (qemu_command_is(line,"audio on")) {
        if (hda.streaming) { console_write("HDA stream already ready.\n");return true; }
        if (hda.pci.ticket || !start(dtb) || !start_ring()) {
            (void)stop();console_write("HDA streaming unavailable.\n");return true;
        }
        hda.next=0;hda.periods=hda.underruns=0;hda.streaming=true;
        w32(hda.stream,(1u<<20)|2);fence();
        console_write("HDA stream ready at 48000 Hz stereo PCM.\n");return true;
    }
    if (qemu_command_is(line,"audio off")) {
        console_write(stop() ? "HDA stream stopped.\n" : "HDA DMA still owned.\n");return true;
    }
    if (qemu_command_is(line,"audio info")) {
        console_write(hda.streaming ? "HDA stream up periods=" : "HDA stream down periods=");console_u64(hda.periods);
        console_write(" underruns=");console_u64(hda.underruns);console_write(" queued=");console_u64(hda.used);
        console_write("\n");return true;
    }
    if (!qemu_command_is(line,"audiotest")) { return false; }
    if (hda.pci.ticket) { console_write("Audio controller still owned after a failure.\n");return true; }
    bool initialized=start(dtb);
    bool played=initialized && play();
    if (!initialized) { console_write("HDA failure at ");console_write(hda.stage);console_write(".\n"); }
    bool clean=stop();
    console_write(played && clean ? "PASS: HDA played a stereo mix through the DMA ring.\n" :
        initialized ? "HDA DMA playback failed.\n" : "HDA initialization failed.\n");
    return true;
}
