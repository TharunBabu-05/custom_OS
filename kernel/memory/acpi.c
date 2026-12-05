#include "acpi.h"

static unsigned u16(const unsigned char *p)
{
    return p[0]|(unsigned)p[1]<<8;
}

static uint32_t u32(const unsigned char *p)
{
    return u16(p)|(uint32_t)u16(p+2)<<16;
}

static uint64_t u64(const unsigned char *p)
{
    return u32(p)|(uint64_t)u32(p+4)<<32;
}

static bool signature(const unsigned char *p,const char *s,unsigned n)
{
    for (unsigned i=0;i<n;++i) {
        if (p[i]!=(unsigned char)s[i]) { return false; }
    }
    return true;
}

static bool checksum(const unsigned char *p,size_t n)
{
    unsigned char sum=0;
    for (size_t i=0;i<n;++i) { sum+=p[i]; }
    return sum==0;
}

static const unsigned char *table(acpi_map_fn map,void *ctx,uint64_t address,unsigned *n)
{
    const unsigned char *p=map(ctx,address,36);
    if (!p) { return 0; }
    *n=u32(p+4);
    if (*n<36 || *n>1048576) { return 0; }
    p=map(ctx,address,*n);
    return p && checksum(p,*n)?p:0;
}

static bool madt(const unsigned char *p,unsigned n,struct acpi_platform *info)
{
    if (n<44) { return false; }
    for (unsigned off=44;off<n;) {
        const unsigned char *e=p+off;
        if (n-off<2 || e[1]<2 || e[1]>n-off) { return false; }
        switch (e[0]) {
        case 11:
            if (e[1]<76) { return false; }
            if (u32(e+12)&1) {
                uint64_t affinity=u64(e+68),interface=u64(e+32);
                if (affinity&~UINT64_C(0xff00ffffff) ||
                    info->cpu_count==ACPI_CPU_LIMIT ||
                    (info->gicc && info->gicc!=interface)) { return false; }
                for (unsigned i=0;i<info->cpu_count;++i) {
                    if (info->cpu[i]==affinity) { return false; }
                }
                info->cpu[info->cpu_count++]=affinity;
                info->gicc=interface;
            }
            break;
        case 12:
            if (e[1]<24 || info->gicd) { return false; }
            info->gicd=u64(e+8);
            info->gic_version=e[20];
            break;
        case 13:
            if (e[1]<24) { return false; }
            if (!info->gic_msi) { info->gic_msi=u64(e+8); }
            break;
        }
        off+=e[1];
    }
    return info->cpu_count && info->gicd && info->gicc && info->gic_version==2 &&
           !(info->gicd&4095) && !(info->gicc&4095);
}

static bool mcfg(const unsigned char *p,unsigned n,struct acpi_platform *info)
{
    if (n<60 || (n-44)%16) { return false; }
    for (unsigned off=44;off<n;off+=16) {
        if (u16(p+off+8)) { continue; }
        if (info->ecam) { return false; }
        info->ecam=u64(p+off);
        info->first_bus=p[off+10];
        info->last_bus=p[off+11];
        if (info->first_bus>info->last_bus || (info->ecam&0xfffff) ||
            info->ecam>UINT64_MAX-((uint64_t)(info->last_bus+1)<<20)) { return false; }
    }
    return info->ecam!=0;
}

bool acpi_read_platform(uint64_t address,acpi_map_fn map,void *ctx,struct acpi_platform *out)
{
    if (!map || !out) { return false; }
    const unsigned char *p=map(ctx,address,20);
    if (!p || !signature(p,"RSD PTR ",8) || !checksum(p,20)) { return false; }
    uint64_t base=u32(p+16);
    unsigned width=4,n;
    if (p[15]>=2) {
        p=map(ctx,address,36);
        if (!p) { return false; }
        n=u32(p+20);
        if (n<36 || n>4096) { return false; }
        p=map(ctx,address,n);
        if (!p || !checksum(p,n)) { return false; }
        if (u64(p+24)) { base=u64(p+24); width=8; }
    }
    p=table(map,ctx,base,&n);
    if (!p || !signature(p,width==8?"XSDT":"RSDT",4) || (n-36)%width) { return false; }
    struct acpi_platform info={.timer_irq=30,.uart=0x9000000};
    bool have_madt=false,have_mcfg=false,have_fadt=false;
    for (unsigned off=36;off<n;off+=width) {
        unsigned length;
        const unsigned char *child=table(map,ctx,width==8?u64(p+off):u32(p+off),&length);
        if (!child) { return false; }
        if (signature(child,"APIC",4)) {
            if (have_madt || !madt(child,length,&info)) { return false; }
            have_madt=true;
        } else if (signature(child,"MCFG",4)) {
            if (have_mcfg || !mcfg(child,length,&info)) { return false; }
            have_mcfg=true;
        } else if (signature(child,"FACP",4)) {
            if (have_fadt || length<131) { return false; }
            unsigned flags=u16(child+129);
            info.psci=(flags&1)!=0;
            info.hvc=(flags&2)!=0;
            have_fadt=true;
        } else if (signature(child,"GTDT",4) && length>=64) {
            info.timer_irq=u32(child+56);
            info.timer_flags=u32(child+60);
        } else if (signature(child,"SPCR",4) && length>=52 && child[40]==0) {
            info.uart=u64(child+44);
        }
    }
    if (!have_madt || !have_fadt || !have_mcfg || !info.psci || !info.uart ||
        info.timer_irq<16 || info.timer_irq>31) { return false; }
    *out=info;
    return true;
}
