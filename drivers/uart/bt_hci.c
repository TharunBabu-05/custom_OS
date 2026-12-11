#include "bt_hci.h"
#include "console.h"
#include "cpu.h"
#include "dt_resources.h"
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
    UART16550_LSR_DR=1u<<0,
    UART16550_LSR_THRE=1u<<5,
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

static enum bt_hci_result wait_event(const struct bt_uart_io *io,uint16_t opcode,
                                     uint8_t *reply,size_t reply_cap,size_t *reply_len)
{
    struct bt_h4_rx rx;
    bt_h4_rx_reset(&rx);
    uint64_t limit=io->hz/2u;
    if (!limit) { limit=100000u; }
    uint64_t start=io->ticks(io->context);
    for (unsigned spins=0;spins<2000000u;++spins) {
        uint8_t b=0;
        if (!io->rx_byte(io->context,&b)) {
            if (io->ticks(io->context)-start>=limit) { return BT_HCI_TIMEOUT; }
            continue;
        }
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

#ifdef OUROS_PI5
static void delay_ms(unsigned ms)
{
    uint64_t hz=timer_frequency();
    if (!hz) { return; }
    uint64_t start=timer_ticks(),span=(hz*ms+999u)/1000u;
    while (timer_ticks()-start<span) { __asm__ volatile("yield"); }
}
struct hw_16550 { uintptr_t base; unsigned shift; };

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
    for (unsigned i=0;i<100000u;++i) {
        if (u_rd(u,UART16550_LSR)&UART16550_LSR_THRE) {
            u_wr(u,UART16550_THR,byte);
            return true;
        }
    }
    return false;
}

static bool hw_rx(void *ctx,uint8_t *out)
{
    const struct hw_16550 *u=ctx;
    if (!(u_rd(u,UART16550_LSR)&UART16550_LSR_DR)) { return false; }
    *out=(uint8_t)(u_rd(u,UART16550_RBR)&0xffu);
    return true;
}

static void run_pi5_bt_probe(const struct bt_uart_desc *d)
{
    struct resource_range claims[3]={
        {RESOURCE_MMIO,0,d->uart_base,d->uart_span},
        {RESOURCE_MMIO,0,d->gpio_base,d->gpio_span},
        {RESOURCE_GPIO,d->gpio_base,d->shutdown_pin,1}
    };
    unsigned nclaims=d->gpio_base ? 3u : 1u;
    unsigned ticket=resource_acquire("bt-hci-probe",claims,nclaims);
    if (!ticket) { console_write("Bluetooth UART/GPIO resource claim busy.\n"); return; }

    const struct hw_16550 u={(uintptr_t)d->uart_base,d->reg_shift};
    uint32_t old_lcr=u_rd(&u,UART16550_LCR),old_mcr=u_rd(&u,UART16550_MCR),old_ier=u_rd(&u,UART16550_IER);
    uint32_t old_dir=0,old_data=0;
    if (d->gpio_base) {
        old_dir=*(volatile uint32_t *)(uintptr_t)(d->gpio_base+BCMSTB_GIO_IODIR);
        old_data=*(volatile uint32_t *)(uintptr_t)(d->gpio_base+BCMSTB_GIO_DATA);
        uint32_t mask=1u<<d->shutdown_pin;
        *(volatile uint32_t *)(uintptr_t)(d->gpio_base+BCMSTB_GIO_IODIR)=old_dir&~mask;
        *(volatile uint32_t *)(uintptr_t)(d->gpio_base+BCMSTB_GIO_DATA)=
            d->gpio_active_high ? (old_data&~mask) : (old_data|mask);
        __asm__ volatile("dsb sy" ::: "memory");
        delay_ms(20u);
        *(volatile uint32_t *)(uintptr_t)(d->gpio_base+BCMSTB_GIO_DATA)=
            d->gpio_active_high ? (old_data|mask) : (old_data&~mask);
        __asm__ volatile("dsb sy" ::: "memory");
        delay_ms(50u);
    }

    u_wr(&u,UART16550_IER,0u);
    uint32_t div=d->clock_hz/(16u*115200u);
    if (!div) { div=1u; }
    u_wr(&u,UART16550_LCR,UART16550_LCR_DLAB|UART16550_LCR_8N1);
    u_wr(&u,UART16550_DLL,div&0xffu);
    u_wr(&u,UART16550_DLM,(div>>8)&0xffu);
    u_wr(&u,UART16550_LCR,UART16550_LCR_8N1);
    u_wr(&u,UART16550_FCR,0x07u);
    u_wr(&u,UART16550_MCR,UART16550_MCR_DTR|UART16550_MCR_RTS|(d->auto_flow ? UART16550_MCR_AFE : 0u));
    uint8_t sink=0;
    while (hw_rx((void *)&u,&sink)) {}

    const struct bt_uart_io io={(void *)&u,hw_tx,hw_rx,hw_ticks,timer_frequency()};
    struct bt_hci_version ver={0};
    enum bt_hci_result r=bt_hci_cmd_sync(&io,BT_HCI_OP_RESET,NULL,0u,NULL,0u,NULL);
    if (r==BT_HCI_OK) { r=bt_hci_read_version(&io,&ver); }

    u_wr(&u,UART16550_MCR,old_mcr);
    u_wr(&u,UART16550_LCR,old_lcr);
    u_wr(&u,UART16550_IER,old_ier);
    if (d->gpio_base) {
        *(volatile uint32_t *)(uintptr_t)(d->gpio_base+BCMSTB_GIO_DATA)=old_data;
        *(volatile uint32_t *)(uintptr_t)(d->gpio_base+BCMSTB_GIO_IODIR)=old_dir;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    bool released=resource_release(ticket);
    if (r==BT_HCI_OK && released) {
        console_write("PASS: BCM43455 HCI_Reset + Local_Version manufacturer=");
        console_hex(ver.manufacturer);
        console_write(" hci_ver="); console_u64(ver.hci_version);
        console_write(" hci_rev="); console_hex(ver.hci_revision);
        console_write("\n");
    } else {
        console_write("Bluetooth HCI probe: "); console_write(bt_hci_error(r));
        console_write(released ? " (claims restored)\n" : " (restore failed)\n");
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
    if (same(line,"btprobe")) {
#ifdef OUROS_PI5
        struct bt_uart_desc d={0};
        if (!bt_dtb || !mmu_dma_compatible() || !bt_hci_discover(bt_board,(const void *)bt_dtb,0x200000,&d)) {
            console_write("Bluetooth HCI UART discovery failed.\n"); return true;
        }
        run_pi5_bt_probe(&d);
#else
        console_write("Bluetooth hardware probe requires a Raspberry Pi 5; use btloop on QEMU.\n");
#endif
        return true;
    }
    return false;
}
