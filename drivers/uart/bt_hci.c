#include "bt_hci.h"
#include "console.h"
#include "cpu.h"
#include "dt_resources.h"
#include "exception.h"
#include "mmu.h"
#include "resources.h"
#include <string.h>

enum {
    UART16550_RBR=0x00u,
    UART16550_THR=0x00u,
    UART16550_DLL=0x00u,
    UART16550_IER=0x04u,
    UART16550_DLM=0x04u,
    UART16550_FCR=0x08u,
    UART16550_LCR=0x0cu,
    UART16550_MCR=0x10u,
    UART16550_LSR=0x14u,
    UART16550_MSR=0x18u,
    UART16550_LSR_DR=1u<<0,
    UART16550_LSR_RX_ERRORS=0x1eu,
    UART16550_LSR_THRE=1u<<5,
    UART16550_LSR_TEMT=1u<<6,
    UART16550_LCR_8N1=0x03u,
    UART16550_LCR_DLAB=0x80u,
    UART16550_MCR_DTR=1u<<0,
    UART16550_MCR_RTS=1u<<1,
    UART16550_MCR_LOOP=1u<<4,
    UART16550_MCR_AFE=1u<<5,
    BCMSTB_GIO_DATA=0x04u,
    BCMSTB_GIO_IODIR=0x08u
};

static const char *bt_board;
static uintptr_t bt_dtb;

static bool same(const char *a,const char *b)
{
    if (!a || !b) { return false; }
    while (*a && *a==*b) { ++a; ++b; }
    return *a==*b;
}

static bool compat_has(const struct dt_node *node,const char *expected)
{
    const unsigned char *p;
    uint32_t n;
    if (dt_node_property(node,"compatible",&p,&n)!=DT_FOUND || !n || p[n-1]) { return false; }
    for (uint32_t i=0;i<n;) {
        if (same((const char *)p+i,expected)) { return true; }
        while (i<n && p[i]) { ++i; }
        ++i;
    }
    return false;
}

static uint64_t bt_pinctrl(const void *dtb,size_t bytes,const struct dt_node *uart)
{
    static const char path[]="/soc@107c000000/pinctrl@7d504100";
    const unsigned char *pins;
    uint32_t n;
    struct dt_node mux,group;
    struct dt_reg_range range;
    char group_path[DT_PATH_CAPACITY];
    if (dt_find_node(dtb,bytes,path,&mux)!=DT_FOUND ||
        !(compat_has(&mux,"brcm,bcm2712c0-pinctrl") || compat_has(&mux,"brcm,bcm2712d0-pinctrl")) ||
        dt_reg_range(dtb,bytes,path,&mux,0,&range)!=DT_REG_CPU ||
        range.cpu!=0x107d504100ULL || range.bytes<16 ||
        dt_node_property(uart,"pinctrl-0",&pins,&n)!=DT_FOUND || n!=8 ||
        dt_find_phandle(dtb,bytes,dt_cell(pins),&group,group_path)!=DT_FOUND ||
        !same(group_path,"/soc@107c000000/pinctrl@7d504100/uarta_24_pins") ||
        dt_find_phandle(dtb,bytes,dt_cell(pins+4),&group,group_path)!=DT_FOUND ||
        !same(group_path,"/soc@107c000000/pinctrl@7d504100/bt_shutdown_pins")) { return 0; }
    return range.cpu;
}

bool bt_hci_discover(const char *board,const void *dtb,size_t bytes,struct bt_uart_desc *out)
{
    if (!dtb || !bytes || !out) { return false; }
    *out=(struct bt_uart_desc){0};
    if (!board || (!same(board,"rpi5") && !same(board,"rpi5-header"))) { return false; }
    static const char uart_path[]="/soc@107c000000/serial@7d50c000";
    static const char bt_path[]="/soc@107c000000/serial@7d50c000/bluetooth";
    struct dt_node unode,bnode,gnode;
    struct dt_reg_range ur,gr;
    if (dt_find_node(dtb,bytes,uart_path,&unode)!=DT_FOUND ||
        !compat_has(&unode,"brcm,bcm7271-uart") ||
        dt_reg_range(dtb,bytes,uart_path,&unode,0,&ur)!=DT_REG_CPU ||
        ur.bytes<0x20u) { return false; }
    if (dt_find_node(dtb,bytes,bt_path,&bnode)!=DT_FOUND ||
        !(compat_has(&bnode,"brcm,bcm43438-bt") || compat_has(&bnode,"brcm,bcm4345c5"))) {
        return false;
    }
    const unsigned char *p;
    uint32_t n;
    uint32_t clk=96000000u,baud=3000000u,shift=2u,irq=0;
    if (dt_node_property(&unode,"clock-frequency",&p,&n)==DT_FOUND && n==4 && dt_cell(p)) { clk=dt_cell(p); }
    if (dt_node_property(&unode,"reg-shift",&p,&n)==DT_FOUND && n==4) { shift=dt_cell(p); }
    /* BCM7271 uses 32-bit MMIO (one word per 16550 register). */
    if (shift!=2 || (ur.cpu&3) || clk<16u*115200u) { return false; }
    if (dt_node_property(&unode,"interrupts",&p,&n)==DT_FOUND && n==12 && dt_cell(p)==0) { irq=32u+dt_cell(p+4); }
    if (dt_node_property(&bnode,"max-speed",&p,&n)==DT_FOUND && n==4 && dt_cell(p)) { baud=dt_cell(p); }

    uint64_t gpio_base=0,gpio_span=0;
    unsigned pin=0;
    bool active_high=true;
    if (dt_node_property(&bnode,"shutdown-gpios",&p,&n)==DT_FOUND && n>=12) {
        char gpath[DT_PATH_CAPACITY];
        if (dt_find_phandle(dtb,bytes,dt_cell(p),&gnode,gpath)!=DT_FOUND ||
            !compat_has(&gnode,"brcm,brcmstb-gpio") ||
            dt_reg_range(dtb,bytes,gpath,&gnode,0,&gr)!=DT_REG_CPU || gr.bytes<0x20u) { return false; }
        gpio_base=gr.cpu;
        gpio_span=gr.bytes;
        pin=dt_cell(p+4);
        if (pin>=32 || (gpio_base&3)) { return false; }
        active_high=(dt_cell(p+8)&1u)==0u;
    }
    *out=(struct bt_uart_desc){
        .found=true,
        .enabled=dt_device_state(dtb,bytes,uart_path)==DT_ENABLED &&
                 dt_local_state(&bnode)==DT_ENABLED,
        .auto_flow=dt_node_property(&unode,"auto-flow-control",&p,&n)==DT_FOUND,
        .gpio_active_high=active_high,
        .uart_base=ur.cpu,.uart_span=ur.bytes,
        .gpio_base=gpio_base,.gpio_span=gpio_span,
        .pinctrl_base=bt_pinctrl(dtb,bytes,&unode),
        .clock_hz=clk,.max_speed=baud,.irq_intid=irq,.reg_shift=shift,
        .shutdown_pin=pin
    };
    return true;
}

bool bt_h4_build_command(uint16_t opcode,const uint8_t *params,uint8_t param_len,
                         uint8_t *frame,size_t cap,size_t *out_len)
{
    if (!frame || !out_len || (param_len && !params) || cap<(size_t)param_len+4u) { return false; }
    frame[0]=BT_H4_CMD;
    frame[1]=(uint8_t)(opcode&0xffu);
    frame[2]=(uint8_t)(opcode>>8);
    frame[3]=param_len;
    if (param_len) { memcpy(frame+4,params,param_len); }
    *out_len=(size_t)param_len+4u;
    return true;
}

void bt_h4_rx_reset(struct bt_h4_rx *rx)
{
    if (!rx) { return; }
    rx->len=0u;
    rx->expected=0u;
    rx->complete=false;
    rx->error=false;
}

static size_t h4_header_size(uint8_t type)
{
    switch (type) {
    case BT_H4_CMD: return 4u;
    case BT_H4_ACL: return 5u;
    case BT_H4_SCO: return 4u;
    case BT_H4_EVT: return 3u;
    default: return 0u;
    }
}

enum bt_hci_result bt_h4_rx_feed(struct bt_h4_rx *rx,uint8_t byte)
{
    if (!rx) { return BT_HCI_ARG; }
    if (rx->complete || rx->error) { bt_h4_rx_reset(rx); }
    if (!rx->len) {
        size_t hdr=h4_header_size(byte);
        if (!hdr) { rx->error=true; return BT_HCI_FRAMING; }
        rx->buf[rx->len++]=byte;
        rx->expected=hdr;
        return BT_HCI_OK;
    }
    if (rx->len>=BT_H4_MAX_FRAME) { rx->error=true; return BT_HCI_OVERFLOW; }
    rx->buf[rx->len++]=byte;
    if (rx->len==h4_header_size(rx->buf[0])) {
        size_t payload=0;
        if (rx->buf[0]==BT_H4_ACL) { payload=(size_t)rx->buf[3]|((size_t)rx->buf[4]<<8); }
        else if (rx->buf[0]==BT_H4_EVT) { payload=rx->buf[2]; }
        else { payload=rx->buf[3]; }
        if (rx->len+payload>BT_H4_MAX_FRAME) { rx->error=true; return BT_HCI_OVERFLOW; }
        rx->expected=rx->len+payload;
    }
    if (rx->len==rx->expected) { rx->complete=true; }
    return BT_HCI_OK;
}

static void drain_rx(const struct bt_uart_io *io)
{
    uint64_t limit=io->hz/500u+1u;
    uint64_t start=io->ticks(io->context),last=start;
    unsigned idle_spins=0;
    for (unsigned count=0;count<512u;++count) {
        uint64_t now=io->ticks(io->context);
        if (now-start>=limit) { break; }
        uint8_t stale=0;
        if (!io->rx_byte(io->context,&stale)) { break; }
        if (now!=last) { last=now;idle_spins=0; }
        else if (++idle_spins>=2048u) { break; }
    }
}

static enum bt_hci_result wait_event(const struct bt_uart_io *io,uint16_t opcode,
                                     uint8_t *reply,size_t reply_cap,size_t *reply_len)
{
    struct bt_h4_rx rx;
    bt_h4_rx_reset(&rx);
    uint64_t limit=io->hz/2u+io->hz%2u;
    uint64_t start=io->ticks(io->context),last=start;
    for (unsigned idle_spins=0;idle_spins<2000000u;) {
        uint64_t now=io->ticks(io->context);
        if (now-start>=limit) { break; }
        if (now!=last) { last=now;idle_spins=0; }
        else { ++idle_spins; }
        uint8_t b=0;
        if (!io->rx_byte(io->context,&b)) { continue; }
        enum bt_hci_result fr=bt_h4_rx_feed(&rx,b);
        if (fr!=BT_HCI_OK) { return fr; }
        if (!rx.complete) { continue; }
        if (rx.buf[0]==BT_H4_EVT && rx.buf[1]==BT_HCI_EVT_CMD_COMPLETE && rx.len>=7u) {
            uint16_t got_op=(uint16_t)rx.buf[4]|((uint16_t)rx.buf[5]<<8);
            if (got_op==opcode) {
                if (rx.buf[6]!=0u) { return BT_HCI_PROTOCOL; }
                size_t extra=rx.len-7u;
                if (reply && extra>reply_cap) { return BT_HCI_OVERFLOW; }
                if (reply && extra) { memcpy(reply,rx.buf+7,extra); }
                if (reply_len) { *reply_len=extra; }
                return BT_HCI_OK;
            }
        }
        if (rx.buf[0]==BT_H4_EVT && rx.buf[1]==0x0f && rx.len==7u &&
            ((uint16_t)rx.buf[5]|((uint16_t)rx.buf[6]<<8))==opcode && rx.buf[3]) { return BT_HCI_PROTOCOL; }
        bt_h4_rx_reset(&rx);
    }
    return BT_HCI_TIMEOUT;
}

enum bt_hci_result bt_hci_cmd_sync(const struct bt_uart_io *io,uint16_t opcode,
                                   const uint8_t *params,uint8_t param_len,
                                   uint8_t *reply,size_t reply_cap,size_t *reply_len)
{
    if (!io || !io->tx_byte || !io->rx_byte || !io->ticks || !io->hz) { return BT_HCI_ARG; }
    if (reply_len) { *reply_len=0u; }
    uint8_t frame[BT_H4_MAX_FRAME];
    size_t len=0;
    if (!bt_h4_build_command(opcode,params,param_len,frame,sizeof(frame),&len)) { return BT_HCI_ARG; }
    for (size_t i=0;i<len;++i) {
        if (!io->tx_byte(io->context,frame[i])) { return BT_HCI_IO; }
    }
    return wait_event(io,opcode,reply,reply_cap,reply_len);
}

enum bt_hci_result bt_hci_read_version(const struct bt_uart_io *io,struct bt_hci_version *out)
{
    if (!out) { return BT_HCI_ARG; }
    uint8_t buf[8]={0};
    size_t n=0;
    enum bt_hci_result r=bt_hci_cmd_sync(io,BT_HCI_OP_READ_LOCAL_VERSION,NULL,0u,buf,sizeof(buf),&n);
    if (r!=BT_HCI_OK) { return r; }
    if (n<8u) { return BT_HCI_PROTOCOL; }
    *out=(struct bt_hci_version){
        .hci_version=buf[0],
        .hci_revision=(uint16_t)buf[1]|((uint16_t)buf[2]<<8),
        .lmp_version=buf[3],
        .manufacturer=(uint16_t)buf[4]|((uint16_t)buf[5]<<8),
        .lmp_subversion=(uint16_t)buf[6]|((uint16_t)buf[7]<<8)
    };
    return BT_HCI_OK;
}

enum bt_hci_result bt_hci_read_bd_addr(const struct bt_uart_io *io,uint8_t addr[6])
{
    if (!addr) { return BT_HCI_ARG; }
    uint8_t buf[6]={0};
    size_t n=0;
    enum bt_hci_result r=bt_hci_cmd_sync(io,BT_HCI_OP_READ_BD_ADDR,NULL,0u,buf,sizeof(buf),&n);
    if (r!=BT_HCI_OK) { return r; }
    if (n<6u) { return BT_HCI_PROTOCOL; }
    memcpy(addr,buf,6u);
    return BT_HCI_OK;
}

enum bt_hci_result bt_hci_passive_scan(const struct bt_uart_io *io,unsigned seconds,unsigned *reports)
{
    if (!io || !reports || !seconds || seconds>5 || !io->hz || io->hz>UINT64_MAX/seconds) { return BT_HCI_ARG; }
    *reports=0;
    const uint8_t parameters[]={0,0x20,0,0x20,0,0,0}; /* passive, 20 ms interval/window, public address */
    const uint8_t enable[]={1,1},disable[]={0,0};
    enum bt_hci_result r=bt_hci_cmd_sync(io,BT_HCI_OP_LE_SCAN_PARAMETERS,parameters,sizeof(parameters),NULL,0,NULL);
    if (r!=BT_HCI_OK) { return r; }
    r=bt_hci_cmd_sync(io,BT_HCI_OP_LE_SCAN_ENABLE,enable,sizeof(enable),NULL,0,NULL);
    if (r==BT_HCI_OK) {
        struct bt_h4_rx rx;
        bt_h4_rx_reset(&rx);
        uint64_t start=io->ticks(io->context),last=start,limit=io->hz*seconds;
        for (unsigned idle_spins=0;idle_spins<20000000u;) {
            uint64_t now=io->ticks(io->context);
            if (now-start>=limit) { break; }
            if (now!=last) { last=now;idle_spins=0; }
            else { ++idle_spins; }
            uint8_t byte;
            if (!io->rx_byte(io->context,&byte)) { continue; }
            r=bt_h4_rx_feed(&rx,byte);
            if (r!=BT_HCI_OK) { break; }
            if (!rx.complete) { continue; }
            if (rx.buf[0]==BT_H4_EVT && rx.buf[1]==0x3e && rx.len>=5 && rx.buf[3]==2) {
                size_t at=5;
                unsigned count=rx.buf[4];
                if (!count) { r=BT_HCI_PROTOCOL;break; }
                for (unsigned i=0;i<count;++i) {
                    if (rx.len-at<10 || rx.buf[at+8]>31 || rx.buf[at+8]>rx.len-at-10) {
                        r=BT_HCI_PROTOCOL;break;
                    }
                    at+=10u+rx.buf[at+8];
                }
                if (r!=BT_HCI_OK || at!=rx.len) { r=BT_HCI_PROTOCOL;break; }
                if (*reports>UINT32_MAX-count) { r=BT_HCI_OVERFLOW;break; }
                *reports+=count;
            }
            bt_h4_rx_reset(&rx);
        }
        if (r==BT_HCI_OK && io->ticks(io->context)-start<limit) { r=BT_HCI_TIMEOUT; }
    }
    drain_rx(io);
    enum bt_hci_result stopped=bt_hci_cmd_sync(io,BT_HCI_OP_LE_SCAN_ENABLE,disable,sizeof(disable),NULL,0,NULL);
    if (stopped!=BT_HCI_OK && r!=BT_HCI_OK) { return BT_HCI_RESTORE; }
    return r==BT_HCI_OK ? stopped : r;
}

const char *bt_hci_error(enum bt_hci_result r)
{
    switch (r) {
    case BT_HCI_OK: return "ok";
    case BT_HCI_ARG: return "bad argument";
    case BT_HCI_TIMEOUT: return "timeout";
    case BT_HCI_FRAMING: return "h4 framing error";
    case BT_HCI_OVERFLOW: return "h4 buffer overflow";
    case BT_HCI_PROTOCOL: return "hci protocol error";
    case BT_HCI_IO: return "uart I/O error";
    case BT_HCI_BUSY: return "resource busy";
    case BT_HCI_RESTORE: return "restore failed";
    default: return "unknown";
    }
}

struct h4_loop_ctx { uint8_t ring[256]; unsigned head,tail; uint64_t fake_ticks; };

static bool loop_tx(void *ctx,uint8_t byte)
{
    struct h4_loop_ctx *l=ctx;
    unsigned next=(l->head+1u)%sizeof(l->ring);
    if (next==l->tail) { return false; }
    l->ring[l->head]=byte;
    l->head=next;
    return true;
}

static bool loop_rx(void *ctx,uint8_t *out)
{
    struct h4_loop_ctx *l=ctx;
    if (l->head==l->tail) { return false; }
    *out=l->ring[l->tail];
    l->tail=(l->tail+1u)%sizeof(l->ring);
    return true;
}

static uint64_t hw_ticks(void *ctx) { (void)ctx; return timer_ticks(); }

struct h4_scan_peer { struct h4_loop_ctx rx;struct bt_h4_rx command;unsigned phase; };

static bool scan_peer_tx(void *context,uint8_t byte)
{
    struct h4_scan_peer *peer=context;
    if (bt_h4_rx_feed(&peer->command,byte)!=BT_HCI_OK) { return false; }
    if (!peer->command.complete) { return true; }
    const uint8_t *cmd=peer->command.buf;
    static const uint8_t parameters[]={1,0x0b,0x20,7,0,0x20,0,0x20,0,0,0};
    static const uint8_t enable[]={1,0x0c,0x20,2,1,1},disable[]={1,0x0c,0x20,2,0,0};
    const uint8_t *expected=peer->phase==0 ? parameters : peer->phase==1 ? enable : disable;
    size_t length=peer->phase==0 ? sizeof(parameters) : sizeof(enable);
    if (peer->phase>2 || peer->command.len!=length) { return false; }
    for (size_t i=0;i<length;++i) { if (cmd[i]!=expected[i]) { return false; } }
    const uint8_t complete[]={4,0x0e,4,1,cmd[1],cmd[2],0};
    for (size_t i=0;i<sizeof(complete);++i) { if (!loop_tx(&peer->rx,complete[i])) { return false; } }
    if (peer->phase==1) {
        const uint8_t advert[]={4,0x3e,13,2,1,0,0,1,2,3,4,5,6,1,0xab,0xc0};
        for (size_t i=0;i<sizeof(advert);++i) { if (!loop_tx(&peer->rx,advert[i])) { return false; } }
    }
    ++peer->phase;bt_h4_rx_reset(&peer->command);return true;
}

static bool scan_peer_rx(void *context,uint8_t *byte)
{ return loop_rx(&((struct h4_scan_peer *)context)->rx,byte); }

static uint64_t scan_peer_ticks(void *context)
{ return ++((struct h4_scan_peer *)context)->rx.fake_ticks; }

#ifdef OUROS_PI5
static void delay_ms(unsigned ms)
{
    uint64_t hz=timer_frequency();
    if (!hz) { return; }
    uint64_t start=timer_ticks(),span=(hz*ms+999u)/1000u;
    while (timer_ticks()-start<span) { __asm__ volatile("yield"); }
}
struct hw_16550 {
    uintptr_t base;
    unsigned shift;
    unsigned rx_bytes,rx_errors;
};

static uint32_t u_rd(const struct hw_16550 *u,unsigned off)
{
    unsigned r=off>>2;
    uint32_t v=*(volatile uint32_t *)(u->base+(r<<u->shift));
    __asm__ volatile("dmb sy" ::: "memory");
    return v;
}

static void u_wr(const struct hw_16550 *u,unsigned off,uint32_t val)
{
    unsigned r=off>>2;
    __asm__ volatile("dsb sy" ::: "memory");
    *(volatile uint32_t *)(u->base+(r<<u->shift))=val;
    __asm__ volatile("dsb sy" ::: "memory");
}

static bool hw_tx(void *ctx,uint8_t byte)
{
    const struct hw_16550 *u=ctx;
    uint64_t start=timer_ticks(),timeout=timer_frequency()/10;
    for (unsigned i=0;i<10000000u && timer_ticks()-start<timeout;++i) {
        if (u_rd(u,UART16550_LSR)&UART16550_LSR_THRE) {
            u_wr(u,UART16550_THR,byte);
            return true;
        }
    }
    return false;
}

static bool hw_rx(void *ctx,uint8_t *out)
{
    struct hw_16550 *u=ctx;
    uint32_t lsr=u_rd(u,UART16550_LSR);
    u->rx_errors|=lsr&UART16550_LSR_RX_ERRORS;
    if (!(lsr&UART16550_LSR_DR)) { return false; }
    *out=(uint8_t)(u_rd(u,UART16550_RBR)&0xffu);
    ++u->rx_bytes;
    return true;
}

static bool set_gpio_bit(uintptr_t addr,uint32_t mask,uint32_t bits)
{
    uint32_t word;
    return exception_mmio_read32(addr,&word) &&
        exception_mmio_write32(addr,(word&~mask)|(bits&mask)) &&
        exception_mmio_read32(addr,&word) && (word&mask)==(bits&mask);
}

static void run_pi5_bt_probe(const struct bt_uart_desc *d,bool scan)
{
    const uintptr_t stepping=0x1001504004ULL;
    const uint64_t hz=timer_frequency();
    if (!hz) { console_write("Bluetooth HCI probe: counter unavailable.\n"); return; }
    uint32_t chip=0;
    if (!d->enabled || !mmu_ensure_enabled() || !mmu_device_mapped(d->uart_base,(size_t)d->uart_span) ||
        (d->gpio_base && !mmu_device_mapped(d->gpio_base,(size_t)d->gpio_span))) {
        console_write("Bluetooth HCI probe skipped: disabled or unmapped UART/GPIO.\n");return;
    }
    if (!d->pinctrl_base || d->gpio_base!=0x107d508500ULL || d->shutdown_pin!=29 ||
        !mmu_device_mapped(d->pinctrl_base,16) || !mmu_device_mapped(stepping,4) ||
        !exception_mmio_read32(stepping,&chip) || (chip!=0x27120030 && chip!=0x27120020 && chip!=0x27120021)) {
        console_write("Bluetooth HCI probe skipped: board pin mapping unverified.\n");return;
    }
    const bool d0=chip==0x27120030;
    const uintptr_t mux=d->pinctrl_base+(d0 ? 8u : 12u);
    struct resource_range claims[]={
        {RESOURCE_MMIO,0,d->uart_base,d->uart_span},
        {RESOURCE_MMIO,0,d->gpio_base,d->gpio_span},
        {RESOURCE_GPIO,d->gpio_base,24,6},
        {RESOURCE_MMIO,0,mux,4}
    };
    unsigned ticket=resource_acquire("bt-hci-probe",claims,sizeof(claims)/sizeof(claims[0]));
    if (!ticket) { console_write("Bluetooth UART/GPIO resource claim busy.\n"); return; }

    struct hw_16550 u={.base=(uintptr_t)d->uart_base,.shift=d->reg_shift};
    const uintptr_t gpio_dir=d->gpio_base+BCMSTB_GIO_IODIR,gpio_data=d->gpio_base+BCMSTB_GIO_DATA;
    uint32_t before_lsr=0,old_dir,old_data;
    if (!exception_mmio_read32(u.base+UART16550_LSR,&before_lsr) || before_lsr==UINT32_MAX ||
        !(before_lsr&UART16550_LSR_TEMT)) {
        (void)resource_release(ticket);
        console_write("Bluetooth HCI probe: UART not idle before reset, LSR=");console_hex(before_lsr);console_write("\n");
        return;
    }
    /* An all-input GPIO bank legitimately reads as all ones in IODIR. */
    if (!exception_mmio_read32(gpio_dir,&old_dir) || !exception_mmio_read32(gpio_data,&old_data)) {
        (void)resource_release(ticket);console_write("Bluetooth shutdown GPIO unreadable.\n");return;
    }
    uint32_t old_mux;
    if (!exception_mmio_read32(mux,&old_mux)) {
        (void)resource_release(ticket);console_write("Bluetooth pin mux unreadable.\n");return;
    }
    /* GPIO24–27 are UART0 and 29 is shutdown. Preserve the WLAN and SD fields. */
    const uint32_t mux_mask=0x00f0ffffu;
    uint32_t requested_mux=(old_mux&~mux_mask)|(d0 ? 0x4444u : 0x4443u),readback;
    if (!exception_mmio_write32(mux,requested_mux) || !exception_mmio_read32(mux,&readback) ||
        readback!=requested_mux) {
        bool restored=exception_mmio_write32(mux,old_mux) && exception_mmio_read32(mux,&readback) && readback==old_mux;
        if (restored) { (void)resource_release(ticket); }
        console_write(restored ? "Bluetooth pin mux setup failed; restored.\n" :
                                   "Bluetooth pin mux restore failed; claims retained.\n");return;
    }
    uint32_t old_lcr=u_rd(&u,UART16550_LCR),old_mcr=u_rd(&u,UART16550_MCR);
    u_wr(&u,UART16550_LCR,old_lcr|UART16550_LCR_DLAB);
    uint32_t old_dll=u_rd(&u,UART16550_DLL),old_dlm=u_rd(&u,UART16550_DLM);
    u_wr(&u,UART16550_LCR,old_lcr&~UART16550_LCR_DLAB);
    uint32_t old_ier=u_rd(&u,UART16550_IER);
    uint32_t old_iir=u_rd(&u,UART16550_FCR);
    u_wr(&u,UART16550_IER,0u);
    const uint32_t mask=1u<<d->shutdown_pin;
    const uint32_t power_on=d->gpio_active_high ? mask : 0;
    const uint32_t power_off=power_on^mask;
    /* Preload the output latch before enabling the output driver. */
    bool reset=exception_mmio_write32(gpio_data,(old_data&~mask)|power_off) &&
        set_gpio_bit(gpio_dir,mask,0) && set_gpio_bit(gpio_data,mask,power_off);
    if (reset) { delay_ms(120u); }

    uint32_t div=(uint32_t)(((uint64_t)d->clock_hz+8u*115200u)/(16u*115200u));
    u_wr(&u,UART16550_LCR,UART16550_LCR_DLAB|UART16550_LCR_8N1);
    u_wr(&u,UART16550_DLL,div&0xffu);
    u_wr(&u,UART16550_DLM,(div>>8)&0xffu);
    bool divisor_set=(u_rd(&u,UART16550_DLL)&0xffu)==(div&0xffu) &&
        (u_rd(&u,UART16550_DLM)&0xffu)==(div>>8);
    u_wr(&u,UART16550_LCR,UART16550_LCR_8N1);
    u_wr(&u,UART16550_FCR,0x07u);
    /* Hold off radio TX while it powers up in fixed-baud mode. */
    u_wr(&u,UART16550_MCR,UART16550_MCR_DTR);

    const struct bt_uart_io io={&u,hw_tx,hw_rx,hw_ticks,hz};
    struct bt_hci_version ver={0};
    uint8_t address[6]={0};unsigned reports=0;
    const char *phase="shutdown-gpio";
    enum bt_hci_result r=BT_HCI_IO;
    if (reset && !divisor_set) { phase="baud-divisor"; }
    if (reset && divisor_set && set_gpio_bit(gpio_data,mask,power_on)) {
        delay_ms(120u);
        u_wr(&u,UART16550_MCR,UART16550_MCR_DTR|UART16550_MCR_RTS);
        phase="hci-reset";
        r=bt_hci_cmd_sync(&io,BT_HCI_OP_RESET,NULL,0u,NULL,0u,NULL);
        if (r==BT_HCI_OK) {
            phase="local-version";
            r=bt_hci_read_version(&io,&ver);
        }
        if (scan && r==BT_HCI_OK) {
            phase="read-bd-addr";
            r=bt_hci_read_bd_addr(&io,address);
        }
        if (scan && r==BT_HCI_OK) {
            phase="le-passive-scan";
            r=bt_hci_passive_scan(&io,3,&reports);
        }
    }
    uint32_t last_lsr=u_rd(&u,UART16550_LSR),last_msr=u_rd(&u,UART16550_MSR);

    bool gpio_restored;
    if (old_dir&mask) {
        /* Input reads return the pin level. Release the driver before
         * restoring the saved latch value, and verify the direction. */
        uint32_t word;
        gpio_restored=set_gpio_bit(gpio_dir,mask,old_dir) &&
            exception_mmio_read32(gpio_data,&word) &&
            exception_mmio_write32(gpio_data,(word&~mask)|(old_data&mask));
    } else {
        gpio_restored=set_gpio_bit(gpio_data,mask,old_data) && set_gpio_bit(gpio_dir,mask,old_dir);
    }
    u_wr(&u,UART16550_MCR,old_mcr);
    u_wr(&u,UART16550_FCR,(old_iir&0xc0u)==0xc0u ? 1u : 0u);
    u_wr(&u,UART16550_LCR,old_lcr|UART16550_LCR_DLAB);
    u_wr(&u,UART16550_DLL,old_dll);
    u_wr(&u,UART16550_DLM,old_dlm);
    u_wr(&u,UART16550_LCR,old_lcr&~UART16550_LCR_DLAB);
    u_wr(&u,UART16550_IER,old_ier);
    u_wr(&u,UART16550_LCR,old_lcr);
    bool restored=exception_mmio_read32(mux,&readback) &&
        exception_mmio_write32(mux,(readback&~mux_mask)|(old_mux&mux_mask)) &&
        exception_mmio_read32(mux,&readback) && (readback&mux_mask)==(old_mux&mux_mask);
    bool released=gpio_restored && restored && resource_release(ticket);
    if (r==BT_HCI_OK && released) {
        console_write("PASS: BCM43455 HCI_Reset + Local_Version manufacturer=");
        console_hex(ver.manufacturer);
        console_write(" hci_ver="); console_u64(ver.hci_version);
        console_write(" hci_rev="); console_hex(ver.hci_revision);
        console_write("\n");
        if (scan) {
            console_write("PASS: Bluetooth passive LE scan reports=");console_u64(reports);
            console_write(" BD_ADDR=");
            uint64_t value=0;
            for (unsigned i=0;i<6;++i) { value|=(uint64_t)address[i]<<(8*i); }
            console_hex(value);console_write("\n");
        }
    } else {
        console_write("Bluetooth HCI probe: "); console_write(bt_hci_error(r));
        console_write(released ? " (claims restored)\n" : " (restore failed)\n");
        console_write("Bluetooth UART status: phase=");console_write(phase);
        console_write(" rx_bytes=");console_u64(u.rx_bytes);
        console_write(" rx_errors=");console_hex(u.rx_errors|(last_lsr&UART16550_LSR_RX_ERRORS));
        console_write(" initial_lsr=");console_hex(before_lsr);
        console_write(" lsr=");console_hex(last_lsr);console_write(" msr=");console_hex(last_msr);
        console_write(" divisor=");console_u64(div);console_write("\n");
    }
}
#endif

static void run_loopback_test(void)
{
    /* Verify full H4 command encode -> ring loopback -> Command Complete parser. */
    struct h4_loop_ctx loop={0};
    uint8_t cmd[16]={0},evt[16]={BT_H4_EVT,BT_HCI_EVT_CMD_COMPLETE,12u,1u,
        (uint8_t)(BT_HCI_OP_READ_LOCAL_VERSION&0xffu),(uint8_t)(BT_HCI_OP_READ_LOCAL_VERSION>>8),0u,
        9u,0x34u,0x12u,9u,0x0fu,0x00u,0x09u,0x22u};
    size_t cmd_len=0;
    bool ok=bt_h4_build_command(BT_HCI_OP_READ_LOCAL_VERSION,NULL,0u,cmd,sizeof(cmd),&cmd_len);
    for (size_t i=0;ok && i<cmd_len;++i) { ok&=loop_tx(&loop,cmd[i]); }
    struct bt_h4_rx rx;
    bt_h4_rx_reset(&rx);
    uint8_t byte=0;
    while (ok && loop_rx(&loop,&byte)) { ok&=bt_h4_rx_feed(&rx,byte)==BT_HCI_OK; }
    ok&=rx.complete && rx.buf[0]==BT_H4_CMD && rx.buf[1]==0x01u && rx.buf[2]==0x10u;
    for (size_t i=0;ok && i<15u;++i) { ok&=loop_tx(&loop,evt[i]); }
    const struct bt_uart_io io={&loop,loop_tx,loop_rx,hw_ticks,timer_frequency() ? timer_frequency() : 1000u};
    struct bt_hci_version ver={0};
    enum bt_hci_result r=ok ? bt_hci_read_version(&io,&ver) : BT_HCI_FRAMING;
    ok&=r==BT_HCI_OK && ver.manufacturer==0x000fu && ver.hci_version==9u && ver.hci_revision==0x1234u;
    console_write(ok ? "PASS: Bluetooth H4 framing, command encode and local-version loopback verified.\n" :
                       "FAIL: Bluetooth H4 loopback test failed.\n");
    struct h4_scan_peer peer={0};
    bt_h4_rx_reset(&peer.command);
    const struct bt_uart_io scan={&peer,scan_peer_tx,scan_peer_rx,scan_peer_ticks,1000};
    unsigned reports=0;
    ok=bt_hci_passive_scan(&scan,1,&reports)==BT_HCI_OK && reports==1 && peer.phase==3;
    console_write(ok ? "PASS: Bluetooth simulated passive LE scan and disable verified.\n" :
                       "FAIL: Bluetooth simulated LE scan failed.\n");
}

void bt_hci_setup(const char *board,uintptr_t dtb)
{
    bt_board=board;
    bt_dtb=dtb;
}

bool bt_hci_command(const char *line)
{
    if (same(line,"btinfo")) {
        struct bt_uart_desc d={0};
        if (!bt_dtb || !bt_hci_discover(bt_board,(const void *)bt_dtb,0x200000,&d)) {
            console_write("Bluetooth HCI UART unavailable on this board DT.\n");
            return true;
        }
        console_write("Bluetooth UART="); console_hex(d.uart_base);
        console_write(" clk="); console_u64(d.clock_hz);
        console_write(" max_speed="); console_u64(d.max_speed);
        console_write(" intid="); console_u64(d.irq_intid);
        console_write(" shutdown_gpio="); console_hex(d.gpio_base);
        console_write(" pin="); console_u64(d.shutdown_pin);
        console_write(d.enabled ? " status=enabled\n" : " status=disabled\n");
        return true;
    }
    if (same(line,"btloop")) {
        run_loopback_test();
        return true;
    }
    if (same(line,"btprobe") || same(line,"btscan")) {
#ifdef OUROS_PI5
        struct bt_uart_desc d={0};
        if (!bt_dtb || !mmu_dma_compatible() || !bt_hci_discover(bt_board,(const void *)bt_dtb,0x200000,&d)) {
            console_write("Bluetooth HCI UART discovery failed.\n"); return true;
        }
        run_pi5_bt_probe(&d,same(line,"btscan"));
#else
        console_write("Bluetooth hardware probe requires a Raspberry Pi 5; use btloop on QEMU.\n");
#endif
        return true;
    }
    return false;
}
