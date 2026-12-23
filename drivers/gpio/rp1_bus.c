#include "rp1_bus.h"
#include "console.h"
#include "cpu.h"
#include "dt_resources.h"
#include "exception.h"
#include "mmu.h"
#include "resources.h"

enum {
    RP1_GPIO_CTRL_FUNC=31u,
    RP1_GPIO_CTRL_OVERRIDES=0x3f000u,
    RP1_GPIO_CTRL_IRQMASK=0x0ff00000u,
    RP1_GPIO_CTRL_IRQEN_RISING=1u<<21,
    RP1_GPIO_CTRL_IRQRESET=1u<<28,
    RP1_GPIO_RIO=5u,
    RP1_GPIO_PROC0_INTE=0x104u,
    RP1_GPIO_PROC0_INTS=0x10cu,
    RP1_GPIO_PCIE_INTE=0x11cu,
    RP1_GPIO_RIO_OUT=0x10000u,
    RP1_GPIO_RIO_OE=0x10004u,
    RP1_GPIO_RIO_SET=0x2000u,
    RP1_GPIO_RIO_CLEAR=0x3000u,
    RP1_GPIO_PAD=0x20000u,
    RP1_GPIO_PAD_INPUT=1u<<6,
    RP1_GPIO_PAD_OUT_DIS=1u<<7
};

enum {
    DW_IC_CON=0x00u,
    DW_IC_TAR=0x04u,
    DW_IC_DATA_CMD=0x10u,
    DW_IC_INTR_MASK=0x30u,
    DW_IC_RAW_INTR_STAT=0x34u,
    DW_IC_CLR_INTR=0x40u,
    DW_IC_CLR_TX_ABRT=0x54u,
    DW_IC_ENABLE=0x6cu,
    DW_IC_STATUS=0x70u,
    DW_IC_TX_ABRT_SOURCE=0x80u,
    DW_IC_ENABLE_STATUS=0x9cu,
    DW_IC_CON_MASTER=1u<<0,
    DW_IC_CON_SPEED_STD=1u<<1,
    DW_IC_CON_RESTART=1u<<5,
    DW_IC_CON_SLAVE_DIS=1u<<6,
    DW_IC_CMD_READ=1u<<8,
    DW_IC_CMD_STOP=1u<<9,
    DW_IC_CMD_RESTART=1u<<10,
    DW_IC_ST_ACTIVITY=1u<<0,
    DW_IC_ST_TFNF=1u<<1,
    DW_IC_ST_TFE=1u<<2,
    DW_IC_ST_RFNE=1u<<3,
    DW_IC_INT_TX_ABRT=1u<<6
};

enum {
    DW_SPI_CTRLR0=0x00u,
    DW_SPI_CTRLR1=0x04u,
    DW_SPI_SSIENR=0x08u,
    DW_SPI_SER=0x10u,
    DW_SPI_BAUDR=0x14u,
    DW_SPI_SR=0x28u,
    DW_SPI_IMR=0x2cu,
    DW_SPI_ICR=0x48u,
    DW_SPI_DR=0x60u,
    DW_SPI_SR_BUSY=1u<<0,
    DW_SPI_SR_TFNF=1u<<1,
    DW_SPI_SR_TFE=1u<<2,
    DW_SPI_SR_RFNE=1u<<3,
    DW_SPI_SRL=1u<<11
};

enum {
    RP1_PWM_GLOBAL_CTRL=0x00u,
    RP1_PWM_SET_UPDATE=1u<<31,
    RP1_PWM_CHAN_BASE=0x14u,
    RP1_PWM_CHAN_STRIDE=0x10u,
    RP1_PWM_CHAN_CTRL=0x00u,
    RP1_PWM_CHAN_RANGE=0x04u,
    RP1_PWM_CHAN_PHASE=0x08u,
    RP1_PWM_CHAN_DUTY=0x0cu,
    RP1_PWM_MODE_TE=1u
};

static void append_hex_offset(char *dst,size_t cap,const char *prefix,uint32_t offset)
{
    static const char hex[]="0123456789abcdef";
    size_t n=0;
    while (*prefix && n+1<cap) { dst[n++]=*prefix++; }
    bool started=false;
    for (int shift=28;shift>=0;shift-=4) {
        unsigned digit=(offset>>shift)&15u;
        if (digit || started || !shift) {
            started=true;
            if (n+1<cap) { dst[n++]=hex[digit]; }
        }
    }
    dst[n]='\0';
}

static bool compat_has(const struct dt_node *node,const char *expected)
{
    const unsigned char *p;
    uint32_t n;
    if (dt_node_property(node,"compatible",&p,&n)!=DT_FOUND || !n || p[n-1]) { return false; }
    for (uint32_t i=0;i<n;) {
        const char *s=(const char *)p+i;
        uint32_t k=0;
        while (s[k] && expected[k] && s[k]==expected[k]) { ++k; }
        if (!s[k] && !expected[k]) { return true; }
        while (i<n && p[i]) { ++i; }
        ++i;
    }
    return false;
}

bool rp1_bus_discover(const void *dtb,size_t bytes,enum rp1_bus_kind kind,unsigned instance,struct rp1_bus_desc *out)
{
    if (!dtb || !bytes || !out) { return false; }
    *out=(struct rp1_bus_desc){0};
    const char *base_path=NULL,*compat=NULL;
    uint32_t base_off=0,min_span=0;
    if (kind==RP1_BUS_I2C) {
        if (instance>6u) { return false; }
        base_path="/axi/pcie@1000120000/rp1/i2c@";
        compat="snps,designware-i2c";
        base_off=0x70000u+instance*0x4000u;
        min_span=0x100u;
    } else if (kind==RP1_BUS_SPI) {
        if (instance>5u) { return false; }
        base_path="/axi/pcie@1000120000/rp1/spi@";
        compat="snps,dw-apb-ssi";
        base_off=0x50000u+instance*0x4000u;
        min_span=0x100u;
    } else if (kind==RP1_BUS_PWM) {
        if (instance>1u) { return false; }
        base_path="/axi/pcie@1000120000/rp1/pwm@";
        compat="raspberrypi,rp1-pwm";
        base_off=0x98000u+instance*0x4000u;
        min_span=0x100u;
    } else {
        return false;
    }

    char path[DT_PATH_CAPACITY];
    append_hex_offset(path,sizeof(path),base_path,base_off);
    struct dt_node node;
    if (dt_find_node(dtb,bytes,path,&node)!=DT_FOUND || !compat_has(&node,compat)) { return false; }
    struct dt_reg_range range;
    /* RP1 child addresses are relative to the peripheral bus at c0:40000000. */
    if (dt_reg_range(dtb,bytes,path,&node,0,&range)!=DT_REG_CPU ||
        range.address!=0xc040000000ULL+base_off || range.bytes<min_span || !range.cpu) { return false; }
    out->kind=kind;
    for (size_t i=0;i<sizeof(out->path);++i) { out->path[i]=path[i]; if (!path[i]) { break; } }
    out->cpu_base=range.cpu;
    out->bytes=range.bytes;
    out->offset=base_off;
    out->enabled=dt_device_state(dtb,bytes,path)==DT_ENABLED;
    const unsigned char *p;
    uint32_t n;
    if (dt_node_property(&node,"interrupts",&p,&n)==DT_FOUND && n>=8) {
        out->irq_line=dt_cell(p);
    }
    return true;
}

bool rp1_bus_live_range(const struct rp1_bus_desc *d,uint64_t *first,uint32_t *last_offset)
{
    if (!d || !first || !last_offset || !d->enabled || !d->bytes ||
        d->offset>=RP1_LIVE_BYTES || d->bytes>RP1_LIVE_BYTES-d->offset) { return false; }
    *first=RP1_LIVE_BASE+d->offset;
    *last_offset=d->offset+(uint32_t)d->bytes-1;
    return true;
}

static bool obs_read(const struct xhci_observer *io,uint32_t off,uint32_t *val)
{
    return io && io->read32 && off+4<=io->span && io->read32(io->context,off,val);
}

enum rp1_gpio_result rp1_gpio_irq_self_test(const struct xhci_observer *gpio,
                                            bool (*write)(void *,uint32_t,uint32_t),
                                            unsigned pin,struct rp1_gpio_sample *sample)
{
    if (!gpio || !write || !sample || pin>=RP1_HEADER_GPIOS) { return RP1_GPIO_IO; }
    const unsigned ctrl_off=4u+8u*pin,stat_off=8u*pin,pad_off=RP1_GPIO_PAD+4u+4u*pin;
    const uint32_t bit=1u<<pin;
    uint32_t orig_ctrl=0,orig_pad=0,orig_out=0,orig_oe=0,proc_inte=0,pcie_inte=0;
    if (!obs_read(gpio,ctrl_off,&orig_ctrl) || !obs_read(gpio,pad_off,&orig_pad) ||
        !obs_read(gpio,RP1_GPIO_RIO_OUT,&orig_out) || !obs_read(gpio,RP1_GPIO_RIO_OE,&orig_oe) ||
        !obs_read(gpio,RP1_GPIO_PROC0_INTE,&proc_inte) || !obs_read(gpio,RP1_GPIO_PCIE_INTE,&pcie_inte)) {
        return RP1_GPIO_IO;
    }
    if ((orig_ctrl&RP1_GPIO_CTRL_FUNC)!=RP1_GPIO_CTRL_FUNC || (orig_oe&bit)) { return RP1_GPIO_BUSY; }
    bool orig_high=(orig_out&bit)!=0u;
    void *ctx=gpio->context;
    uint32_t cfg=(orig_ctrl&~(RP1_GPIO_CTRL_FUNC|RP1_GPIO_CTRL_OVERRIDES|RP1_GPIO_CTRL_IRQMASK))|
                 RP1_GPIO_RIO|RP1_GPIO_CTRL_IRQEN_RISING|RP1_GPIO_CTRL_IRQRESET;
    uint32_t pad=(orig_pad&~RP1_GPIO_PAD_OUT_DIS)|RP1_GPIO_PAD_INPUT;
    enum rp1_gpio_result res=RP1_GPIO_IO;
    uint32_t ints_high=0,ints_cleared=0,status=0;

    if (write(ctx,RP1_GPIO_PROC0_INTE,proc_inte&~bit) &&
        write(ctx,pad_off,pad) &&
        write(ctx,RP1_GPIO_RIO_OUT+RP1_GPIO_RIO_CLEAR,bit) &&
        write(ctx,RP1_GPIO_RIO_OE+RP1_GPIO_RIO_SET,bit) &&
        write(ctx,ctrl_off,cfg) &&
        write(ctx,RP1_GPIO_PROC0_INTE,proc_inte|bit) &&
        write(ctx,RP1_GPIO_RIO_OUT+RP1_GPIO_RIO_SET,bit) &&
        obs_read(gpio,stat_off,&status) &&
        obs_read(gpio,RP1_GPIO_PROC0_INTS,&ints_high)) {
        if (!(ints_high&bit)) {
            res=RP1_GPIO_SIGNAL;
        } else if (!write(ctx,ctrl_off,(cfg&~RP1_GPIO_CTRL_IRQEN_RISING)|RP1_GPIO_CTRL_IRQRESET) ||
                   !obs_read(gpio,RP1_GPIO_PROC0_INTS,&ints_cleared)) {
            res=RP1_GPIO_IO;
        } else {
            res=(ints_cleared&bit) ? RP1_GPIO_SIGNAL : RP1_GPIO_OK;
        }
        *sample=(struct rp1_gpio_sample){
            .step=0,.pin=pin,.status=status,.expected=true,
            .pad=(ints_high&bit)!=0,.rio=(ints_cleared&bit)==0
        };
    }

    bool restored=write(ctx,RP1_GPIO_PROC0_INTE,proc_inte);
    restored&=write(ctx,RP1_GPIO_PCIE_INTE,pcie_inte);
    restored&=write(ctx,RP1_GPIO_RIO_OE+RP1_GPIO_RIO_CLEAR,bit);
    restored&=write(ctx,RP1_GPIO_RIO_OUT+(orig_high ? RP1_GPIO_RIO_SET : RP1_GPIO_RIO_CLEAR),bit);
    restored&=write(ctx,ctrl_off,orig_ctrl|RP1_GPIO_CTRL_IRQRESET);
    restored&=write(ctx,pad_off,orig_pad);
    uint32_t rb_ctrl=0,rb_pad=0;
    restored&=obs_read(gpio,ctrl_off,&rb_ctrl) && obs_read(gpio,pad_off,&rb_pad) &&
              (rb_ctrl&~RP1_GPIO_CTRL_IRQRESET)==(orig_ctrl&~RP1_GPIO_CTRL_IRQRESET) &&
              rb_pad==orig_pad;
    return restored ? res : RP1_GPIO_RESTORE;
}

static bool bus_poll(const struct rp1_bus_io *io,uint32_t reg,uint32_t mask,uint32_t expected,uint32_t *last)
{
    uint64_t limit=io->hz/10u;
    if (!limit) { limit=10000u; }
    uint64_t start=io->ticks(io->context);
    for (unsigned spins=0;spins<200000u;++spins) {
        uint32_t v=0;
        if (!io->read32(io->context,reg,&v)) { return false; }
        if (last) { *last=v; }
        if ((v&mask)==expected) { return true; }
        if (io->ticks(io->context)-start>=limit) { break; }
    }
    return false;
}

enum rp1_bus_result rp1_i2c_xfer(const struct rp1_bus_io *io,uint16_t addr7,
                                 const uint8_t *tx,size_t tx_len,
                                 uint8_t *rx,size_t rx_len,uint32_t *abort_source)
{
    if (abort_source) { *abort_source=0; }
    if (!io || !io->read32 || !io->write32 || !io->ticks || !io->hz ||
        addr7>0x7fu || (!tx_len && !rx_len) || (tx_len && !tx) || (rx_len && !rx)) {
        return RP1_BUS_ARG;
    }
    uint32_t orig_con=0,orig_tar=0,orig_imr=0,orig_en=0,status=0;
    if (!io->read32(io->context,DW_IC_STATUS,&status) ||
        !io->read32(io->context,DW_IC_CON,&orig_con) ||
        !io->read32(io->context,DW_IC_TAR,&orig_tar) ||
        !io->read32(io->context,DW_IC_INTR_MASK,&orig_imr) ||
        !io->read32(io->context,DW_IC_ENABLE,&orig_en)) {
        return RP1_BUS_IO;
    }
    if (status&DW_IC_ST_ACTIVITY) { return RP1_BUS_BUSY; }

    enum rp1_bus_result res=RP1_BUS_OK;
    if (!io->write32(io->context,DW_IC_ENABLE,0u) ||
        !bus_poll(io,DW_IC_ENABLE_STATUS,1u,0u,NULL)) {
        return RP1_BUS_TIMEOUT;
    }
    uint32_t ignored=0;
    (void)io->read32(io->context,DW_IC_CLR_INTR,&ignored);
    (void)io->read32(io->context,DW_IC_CLR_TX_ABRT,&ignored);

    uint32_t con=DW_IC_CON_MASTER|DW_IC_CON_SPEED_STD|DW_IC_CON_RESTART|DW_IC_CON_SLAVE_DIS;
    if (!io->write32(io->context,DW_IC_INTR_MASK,0u) ||
        !io->write32(io->context,DW_IC_CON,con) ||
        !io->write32(io->context,DW_IC_TAR,addr7) ||
        !io->write32(io->context,DW_IC_ENABLE,1u) ||
        !bus_poll(io,DW_IC_ENABLE_STATUS,1u,1u,NULL)) {
        res=RP1_BUS_IO;
        goto restore;
    }

    for (size_t i=0;i<tx_len;++i) {
        if (!bus_poll(io,DW_IC_STATUS,DW_IC_ST_TFNF,DW_IC_ST_TFNF,NULL)) { res=RP1_BUS_TIMEOUT; goto restore; }
        uint32_t cmd=tx[i]|((i+1u==tx_len && !rx_len) ? DW_IC_CMD_STOP : 0u);
        if (!io->write32(io->context,DW_IC_DATA_CMD,cmd)) { res=RP1_BUS_IO; goto restore; }
        uint32_t raw=0;
        if (io->read32(io->context,DW_IC_RAW_INTR_STAT,&raw) && (raw&DW_IC_INT_TX_ABRT)) {
            if (abort_source) { (void)io->read32(io->context,DW_IC_TX_ABRT_SOURCE,abort_source); }
            (void)io->read32(io->context,DW_IC_CLR_TX_ABRT,&ignored);
            res=RP1_BUS_ABORT;
            goto restore;
        }
    }

    for (size_t i=0;i<rx_len;++i) {
        if (!bus_poll(io,DW_IC_STATUS,DW_IC_ST_TFNF,DW_IC_ST_TFNF,NULL)) { res=RP1_BUS_TIMEOUT; goto restore; }
        uint32_t cmd=DW_IC_CMD_READ|((i==0 && tx_len>0u) ? DW_IC_CMD_RESTART : 0u)|
                     ((i+1u==rx_len) ? DW_IC_CMD_STOP : 0u);
        if (!io->write32(io->context,DW_IC_DATA_CMD,cmd)) { res=RP1_BUS_IO; goto restore; }
        uint64_t start=io->ticks(io->context),limit=io->hz/10u;
        if (!limit) { limit=10000u; }
        bool got=false;
        for (unsigned spins=0;spins<200000u;++spins) {
            uint32_t raw=0,st=0;
            if (!io->read32(io->context,DW_IC_RAW_INTR_STAT,&raw) || !io->read32(io->context,DW_IC_STATUS,&st)) {
                res=RP1_BUS_IO; goto restore;
            }
            if (raw&DW_IC_INT_TX_ABRT) {
                if (abort_source) { (void)io->read32(io->context,DW_IC_TX_ABRT_SOURCE,abort_source); }
                (void)io->read32(io->context,DW_IC_CLR_TX_ABRT,&ignored);
                res=RP1_BUS_ABORT; goto restore;
            }
            if (st&DW_IC_ST_RFNE) {
                uint32_t d=0;
                if (!io->read32(io->context,DW_IC_DATA_CMD,&d)) { res=RP1_BUS_IO; goto restore; }
                rx[i]=(uint8_t)(d&0xffu);
                got=true;
                break;
            }
            if (io->ticks(io->context)-start>=limit) { break; }
        }
        if (!got) { res=RP1_BUS_TIMEOUT; goto restore; }
    }

    if (!bus_poll(io,DW_IC_STATUS,DW_IC_ST_TFE|DW_IC_ST_ACTIVITY,DW_IC_ST_TFE,NULL)) {
        res=RP1_BUS_TIMEOUT;
    }

restore:
    (void)io->write32(io->context,DW_IC_ENABLE,0u);
    (void)bus_poll(io,DW_IC_ENABLE_STATUS,1u,0u,NULL);
    (void)io->read32(io->context,DW_IC_CLR_TX_ABRT,&ignored);
    (void)io->read32(io->context,DW_IC_CLR_INTR,&ignored);
    bool clean=io->write32(io->context,DW_IC_CON,orig_con) &&
               io->write32(io->context,DW_IC_TAR,orig_tar) &&
               io->write32(io->context,DW_IC_INTR_MASK,orig_imr) &&
               io->write32(io->context,DW_IC_ENABLE,orig_en);
    uint32_t rb_con=0,rb_tar=0,rb_imr=0;
    clean&=io->read32(io->context,DW_IC_CON,&rb_con) && rb_con==orig_con &&
           io->read32(io->context,DW_IC_TAR,&rb_tar) && rb_tar==orig_tar &&
           io->read32(io->context,DW_IC_INTR_MASK,&rb_imr) && rb_imr==orig_imr;
    return clean ? res : RP1_BUS_RESTORE;
}

enum rp1_bus_result rp1_spi_xfer(const struct rp1_bus_io *io,unsigned mode,uint16_t divider,
                                 unsigned cs,bool loopback,
                                 const uint8_t *tx,uint8_t *rx,size_t len)
{
    if (!io || !io->read32 || !io->write32 || !io->ticks || !io->hz ||
        mode>3u || (divider&1u) || divider<2u || cs>3u || !len) {
        return RP1_BUS_ARG;
    }
    uint32_t orig_en=0,orig_c0=0,orig_baud=0,orig_ser=0,orig_imr=0,sr=0;
    if (!io->read32(io->context,DW_SPI_SR,&sr) ||
        !io->read32(io->context,DW_SPI_SSIENR,&orig_en) ||
        !io->read32(io->context,DW_SPI_CTRLR0,&orig_c0) ||
        !io->read32(io->context,DW_SPI_BAUDR,&orig_baud) ||
        !io->read32(io->context,DW_SPI_SER,&orig_ser) ||
        !io->read32(io->context,DW_SPI_IMR,&orig_imr)) {
        return RP1_BUS_IO;
    }
    if (sr&DW_SPI_SR_BUSY) { return RP1_BUS_BUSY; }

    enum rp1_bus_result res=RP1_BUS_OK;
    uint32_t ignored=0;
    if (!io->write32(io->context,DW_SPI_SSIENR,0u)) { return RP1_BUS_IO; }
    (void)io->read32(io->context,DW_SPI_ICR,&ignored);

    /* Probe whether DFS resides at [3:0] (legacy) or [20:16] (DFS32). */
    uint32_t probe=0;
    if (!io->write32(io->context,DW_SPI_CTRLR0,0x0fu) || !io->read32(io->context,DW_SPI_CTRLR0,&probe)) {
        res=RP1_BUS_IO; goto restore;
    }
    bool dfs32=(probe&0x0fu)==0u;
    uint32_t c0=((mode&3u)<<6)|(loopback ? DW_SPI_SRL : 0u)|(dfs32 ? (7u<<16) : 7u);

    if (!io->write32(io->context,DW_SPI_IMR,0u) ||
        !io->write32(io->context,DW_SPI_CTRLR0,c0) ||
        !io->write32(io->context,DW_SPI_CTRLR1,0u) ||
        !io->write32(io->context,DW_SPI_BAUDR,divider) ||
        !io->write32(io->context,DW_SPI_SER,1u<<cs) ||
        !io->write32(io->context,DW_SPI_SSIENR,1u)) {
        res=RP1_BUS_IO; goto restore;
    }

    for (size_t i=0;i<len;++i) {
        if (!bus_poll(io,DW_SPI_SR,DW_SPI_SR_TFNF,DW_SPI_SR_TFNF,NULL)) { res=RP1_BUS_TIMEOUT; goto restore; }
        uint32_t out_byte=tx ? tx[i] : 0xffu;
        if (!io->write32(io->context,DW_SPI_DR,out_byte)) { res=RP1_BUS_IO; goto restore; }
        if (!bus_poll(io,DW_SPI_SR,DW_SPI_SR_RFNE,DW_SPI_SR_RFNE,NULL)) { res=RP1_BUS_TIMEOUT; goto restore; }
        uint32_t in_word=0;
        if (!io->read32(io->context,DW_SPI_DR,&in_word)) { res=RP1_BUS_IO; goto restore; }
        if (rx) { rx[i]=(uint8_t)(in_word&0xffu); }
    }
    if (!bus_poll(io,DW_SPI_SR,DW_SPI_SR_TFE|DW_SPI_SR_BUSY,DW_SPI_SR_TFE,NULL)) {
        res=RP1_BUS_TIMEOUT;
    }

restore:
    (void)io->write32(io->context,DW_SPI_SSIENR,0u);
    (void)io->write32(io->context,DW_SPI_SER,orig_ser);
    bool clean=io->write32(io->context,DW_SPI_CTRLR0,orig_c0) &&
               io->write32(io->context,DW_SPI_BAUDR,orig_baud) &&
               io->write32(io->context,DW_SPI_IMR,orig_imr) &&
               io->write32(io->context,DW_SPI_SSIENR,orig_en);
    uint32_t rb_c0=0,rb_baud=0,rb_imr=0;
    clean&=io->read32(io->context,DW_SPI_CTRLR0,&rb_c0) && rb_c0==orig_c0 &&
           io->read32(io->context,DW_SPI_BAUDR,&rb_baud) && rb_baud==orig_baud &&
           io->read32(io->context,DW_SPI_IMR,&rb_imr) && rb_imr==orig_imr;
    return clean ? res : RP1_BUS_RESTORE;
}

enum rp1_bus_result rp1_pwm_configure(const struct rp1_bus_io *io,unsigned channel,
                                      uint32_t range,uint32_t duty,
                                      struct rp1_pwm_saved *saved)
{
    if (!io || !io->read32 || !io->write32 || !saved || channel>=4u || !range || duty>range) {
        return RP1_BUS_ARG;
    }
    uint32_t base=RP1_PWM_CHAN_BASE+channel*RP1_PWM_CHAN_STRIDE;
    struct rp1_pwm_saved snap={0};
    if (!io->read32(io->context,RP1_PWM_GLOBAL_CTRL,&snap.global_ctrl) ||
        !io->read32(io->context,base+RP1_PWM_CHAN_CTRL,&snap.chan_ctrl) ||
        !io->read32(io->context,base+RP1_PWM_CHAN_RANGE,&snap.range) ||
        !io->read32(io->context,base+RP1_PWM_CHAN_PHASE,&snap.phase) ||
        !io->read32(io->context,base+RP1_PWM_CHAN_DUTY,&snap.duty)) {
        return RP1_BUS_IO;
    }
    snap.valid=true;
    *saved=snap;

    if (!io->write32(io->context,base+RP1_PWM_CHAN_CTRL,RP1_PWM_MODE_TE) ||
        !io->write32(io->context,base+RP1_PWM_CHAN_PHASE,0u) ||
        !io->write32(io->context,base+RP1_PWM_CHAN_RANGE,range) ||
        !io->write32(io->context,base+RP1_PWM_CHAN_DUTY,duty) ||
        !io->write32(io->context,RP1_PWM_GLOBAL_CTRL,(snap.global_ctrl&(15u))|(1u<<channel)|RP1_PWM_SET_UPDATE)) {
        return RP1_BUS_IO;
    }
    uint32_t rb_range=0,rb_duty=0;
    if (!io->read32(io->context,base+RP1_PWM_CHAN_RANGE,&rb_range) ||
        !io->read32(io->context,base+RP1_PWM_CHAN_DUTY,&rb_duty) ||
        rb_range!=range || rb_duty!=duty) {
        return RP1_BUS_IO;
    }
    return RP1_BUS_OK;
}

enum rp1_bus_result rp1_pwm_restore(const struct rp1_bus_io *io,unsigned channel,
                                    const struct rp1_pwm_saved *saved)
{
    if (!io || !io->read32 || !io->write32 || !saved || !saved->valid || channel>=4u) {
        return RP1_BUS_ARG;
    }
    uint32_t base=RP1_PWM_CHAN_BASE+channel*RP1_PWM_CHAN_STRIDE;
    if (!io->write32(io->context,base+RP1_PWM_CHAN_CTRL,saved->chan_ctrl) ||
        !io->write32(io->context,base+RP1_PWM_CHAN_PHASE,saved->phase) ||
        !io->write32(io->context,base+RP1_PWM_CHAN_RANGE,saved->range) ||
        !io->write32(io->context,base+RP1_PWM_CHAN_DUTY,saved->duty) ||
        !io->write32(io->context,RP1_PWM_GLOBAL_CTRL,(saved->global_ctrl&15u)|RP1_PWM_SET_UPDATE)) {
        return RP1_BUS_RESTORE;
    }
    uint32_t rb_ctrl=0,rb_range=0,rb_duty=0;
    if (!io->read32(io->context,base+RP1_PWM_CHAN_CTRL,&rb_ctrl) || rb_ctrl!=saved->chan_ctrl ||
        !io->read32(io->context,base+RP1_PWM_CHAN_RANGE,&rb_range) || rb_range!=saved->range ||
        !io->read32(io->context,base+RP1_PWM_CHAN_DUTY,&rb_duty) || rb_duty!=saved->duty) {
        return RP1_BUS_RESTORE;
    }
    return RP1_BUS_OK;
}

const char *rp1_bus_error(enum rp1_bus_result r)
{
    switch (r) {
    case RP1_BUS_OK: return "ok";
    case RP1_BUS_ARG: return "bad argument";
    case RP1_BUS_BUSY: return "bus busy";
    case RP1_BUS_TIMEOUT: return "timeout";
    case RP1_BUS_ABORT: return "tx abort";
    case RP1_BUS_IO: return "I/O error";
    case RP1_BUS_RESTORE: return "restore failed";
    default: return "unknown";
    }
}

#ifdef OUROS_PI5
static bool mmio_read(void *ctx,uint32_t off,uint32_t *out)
{ return exception_mmio_read32((uintptr_t)ctx+off,out); }
static bool mmio_write(void *ctx,uint32_t off,uint32_t val)
{ return exception_mmio_write32((uintptr_t)ctx+off,val); }
static uint64_t bus_ticks(void *ctx) { (void)ctx; return timer_ticks(); }

static void report_bus_table(const void *dtb)
{
    console_write("RP1 bus tests require enabled nodes and validated live PCIe spans.\n");
    static const struct { enum rp1_bus_kind kind; const char *label; unsigned count; } table[]={
        {RP1_BUS_I2C,"i2c",7},{RP1_BUS_SPI,"spi",6},{RP1_BUS_PWM,"pwm",2}
    };
    for (unsigned t=0;t<3;++t) {
        for (unsigned i=0;i<table[t].count;++i) {
            struct rp1_bus_desc d;
            if (!rp1_bus_discover(dtb,0x200000,table[t].kind,i,&d)) { continue; }
            console_write(table[t].label); console_u64(i);
            console_write(" "); console_write(d.path);
            console_write(" mmio="); console_hex(d.cpu_base);
            console_write(" irq_line="); console_u64(d.irq_line);
            console_write(d.enabled ? " status=enabled\n" : " status=disabled\n");
        }
    }
}
#endif

static bool same(const char *a,const char *b) { while (*a && *a==*b) { ++a; ++b; } return *a==*b; }

static bool starts_with(const char *s,const char *prefix)
{ while (*prefix && *s==*prefix) { ++s; ++prefix; } return !*prefix; }

#ifdef OUROS_PI5
static bool parse_i2c_addr(const char *text,uint16_t *out)
{
    if (!text || !text[0]) { return false; }
    unsigned base=10u;
    if (text[0]=='0' && (text[1]=='x' || text[1]=='X')) { base=16u;text+=2; }
    if (!text[0]) { return false; }
    unsigned value=0;
    for (;*text;++text) {
        unsigned d;
        if (*text>='0' && *text<='9') { d=(unsigned)(*text-'0'); }
        else if (base==16u && *text>='a' && *text<='f') { d=(unsigned)(*text-'a'+10); }
        else if (base==16u && *text>='A' && *text<='F') { d=(unsigned)(*text-'A'+10); }
        else { return false; }
        value=value*base+d;
        if (value>0x7fu) { return false; }
    }
    if (value<0x08u || value>0x77u) { return false; }
    *out=(uint16_t)value;
    return true;
}
#endif

bool rp1_bus_command(const char *line,uintptr_t dtb,uintptr_t uart)
{
#ifdef OUROS_PI5
    if (same(line,"rp1businfo")) {
        report_bus_table((const void *)dtb);
        return true;
    }
    if (same(line,"rp1i2cprobe") || starts_with(line,"rp1i2cprobe ")) {
        uint16_t addr=0;
        if (!starts_with(line,"rp1i2cprobe ") || !parse_i2c_addr(line+12,&addr)) {
            console_write("Usage: rp1i2cprobe <addr7> (0x08..0x77)\n");
            return true;
        }
        struct rp1_bus_desc d;
        if (uart!=RP1_LIVE_BASE+0x30000 || !rp1_bus_discover((const void *)dtb,0x200000,RP1_BUS_I2C,0u,&d)) {
            console_write("RP1 I2C node unavailable.\n"); return true;
        }
        if (!d.enabled) { console_write("RP1 I2C probe skipped: disabled in device tree.\n"); return true; }
        uint64_t base;uint32_t last;
        const struct xhci_observer bridge={mmio_read,(void *)RP1_PCIE_BASE,0x4100};
        if (!rp1_bus_live_range(&d,&base,&last) || !mmu_ensure_enabled() ||
            !mmu_device_mapped(RP1_PCIE_BASE,bridge.span) || !mmu_device_mapped(base,(size_t)d.bytes) ||
            rp1_reachable(&bridge,last)!=RP1_SNAPSHOT_OK) {
            console_write("RP1 I2C probe skipped: live PCIe register span unavailable.\n"); return true;
        }
        const struct resource_range claim={RESOURCE_MMIO,0,base,d.bytes};
        unsigned ticket=resource_acquire("rp1-i2c-probe",&claim,1);
        if (!ticket) { console_write("RP1 I2C claim busy.\n"); return true; }
        const struct rp1_bus_io io={(void *)(uintptr_t)base,mmio_read,mmio_write,bus_ticks,timer_frequency()};
        uint8_t byte=0;
        uint32_t abort=0;
        enum rp1_bus_result res=rp1_i2c_xfer(&io,addr,NULL,0u,&byte,1u,&abort);
        if (res!=RP1_BUS_RESTORE) { (void)resource_release(ticket); }
        console_write(res==RP1_BUS_OK ? "PASS: RP1 I2C probe read 1 byte and restored controller.\n" : rp1_bus_error(res));
        if (res!=RP1_BUS_OK) {
            if (abort) { console_write(" abort="); console_hex(abort); }
            console_write("\n");
        }
        return true;
    }
    if (same(line,"rp1gpioirq")) {
        if (uart!=RP1_LIVE_BASE+0x30000 || !mmu_dma_compatible() || !rp1_gpio_description((const void *)dtb,0x200000)) {
            console_write("RP1 GPIO IRQ self-test unavailable on this Pi 5 profile.\n"); return true;
        }
        const struct xhci_observer gpio={mmio_read,(void *)RP1_GPIO_BASE,RP1_GPIO_SPAN};
        const struct resource_range claim={RESOURCE_GPIO,RP1_GPIO_BASE,17u,1u};
        unsigned ticket=resource_acquire("rp1-gpio-irq",&claim,1);
        if (!ticket) { console_write("RP1 GPIO 17 claim busy.\n"); return true; }
        struct rp1_gpio_sample sample={0};
        enum rp1_gpio_result r=rp1_gpio_irq_self_test(&gpio,mmio_write,17u,&sample);
        if (r!=RP1_GPIO_RESTORE) { (void)resource_release(ticket); }
        console_write(r==RP1_GPIO_OK ? "PASS: RP1 GPIO 17 rising-edge IRQ latched, cleared, and restored.\n" :
                      r==RP1_GPIO_BUSY ? "RP1 GPIO 17 not isolated.\n" : "FAIL: RP1 GPIO IRQ test failed.\n");
        return true;
    }
    if (same(line,"rp1spitest") || same(line,"rp1pwmtest")) {
        bool do_pwm=same(line,"rp1pwmtest");
        struct rp1_bus_desc d;
        if (uart!=RP1_LIVE_BASE+0x30000 ||
            !rp1_bus_discover((const void *)dtb,0x200000,do_pwm ? RP1_BUS_PWM : RP1_BUS_SPI,0u,&d)) {
            console_write("RP1 bus node unavailable.\n"); return true;
        }
        if (!d.enabled) { console_write("RP1 bus test skipped: disabled in device tree.\n");return true; }
        uint64_t base;uint32_t last;
        const struct xhci_observer bridge={mmio_read,(void *)RP1_PCIE_BASE,0x4100};
        if (!rp1_bus_live_range(&d,&base,&last) || !mmu_ensure_enabled() ||
            !mmu_device_mapped(RP1_PCIE_BASE,bridge.span) || !mmu_device_mapped(base,(size_t)d.bytes) ||
            rp1_reachable(&bridge,last)!=RP1_SNAPSHOT_OK) {
            console_write("RP1 bus test skipped: live PCIe register span unavailable.\n");return true;
        }
        const struct resource_range claim={RESOURCE_MMIO,0,base,d.bytes};
        unsigned ticket=resource_acquire(do_pwm ? "rp1-pwm-test" : "rp1-spi-test",&claim,1);
        if (!ticket) { console_write("RP1 bus claim busy.\n"); return true; }
        const struct rp1_bus_io io={(void *)(uintptr_t)base,mmio_read,mmio_write,bus_ticks,timer_frequency()};
        enum rp1_bus_result res;
        if (do_pwm) {
            struct rp1_pwm_saved saved={0};
            res=rp1_pwm_configure(&io,0u,1000u,250u,&saved);
            if (saved.valid) {
                enum rp1_bus_result rr=rp1_pwm_restore(&io,0u,&saved);
                if (rr!=RP1_BUS_OK) { res=rr; }
            }
        } else {
            static const uint8_t tx[4]={0xa5u,0x5au,0x3cu,0xc3u};
            uint8_t rx[4]={0};
            res=rp1_spi_xfer(&io,0u,16u,0u,true,tx,rx,sizeof(tx));
            if (res==RP1_BUS_OK) {
                for (unsigned i=0;i<4u;++i) { if (rx[i]!=tx[i]) { res=RP1_BUS_IO; } }
            }
        }
        if (res!=RP1_BUS_RESTORE) { (void)resource_release(ticket); }
        console_write(res==RP1_BUS_OK ? "PASS: RP1 bus test passed and claims restored.\n" : rp1_bus_error(res));
        if (res!=RP1_BUS_OK) { console_write("\n"); }
        return true;
    }
#else
    (void)dtb; (void)uart;
    if (same(line,"rp1businfo") || same(line,"rp1gpioirq") || same(line,"rp1spitest") ||
        same(line,"rp1pwmtest") || same(line,"rp1i2cprobe") || starts_with(line,"rp1i2cprobe ")) {
        console_write("RP1 header bus commands require a Raspberry Pi 5.\n");
        return true;
    }
#endif
    return false;
}
