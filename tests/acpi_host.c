#include "acpi.h"
#include "host_assert.h"
#include <stdio.h>
#include <string.h>

static unsigned char memory[2048];

static void number(unsigned char *p,uint64_t value,unsigned bytes)
{
    for (unsigned i=0;i<bytes;++i) { p[i]=(unsigned char)(value>>(8*i)); }
}

static void checksum(unsigned char *p,unsigned n,unsigned index)
{
    p[index]=0;
    for (unsigned i=0;i<n;++i) {
        if (i!=index) { p[index]-=p[i]; }
    }
}

static unsigned char *table(unsigned pos,const char *sig,unsigned length)
{
    unsigned char *p=memory+pos;
    memcpy(p,sig,4);
    number(p+4,length,4);
    return p;
}

static const void *map(void *unused,uint64_t address,size_t bytes)
{
    (void)unused;
    return address<sizeof(memory) && bytes<=sizeof(memory)-address ? memory+address : NULL;
}

int main(void)
{
    const unsigned xsdt=64,madt=128,fadt=384,mcfg=640;
    memcpy(memory,"RSD PTR ",8);
    memory[15]=2;
    number(memory+20,36,4);
    number(memory+24,xsdt,8);
    checksum(memory,20,8);
    checksum(memory,36,32);
    unsigned char *root=table(xsdt,"XSDT",60);
    number(root+36,madt,8);number(root+44,fadt,8);number(root+52,mcfg,8);
    checksum(root,60,9);
    unsigned char *apic=table(madt,"APIC",228);
    for (unsigned i=0;i<2;++i) {
        unsigned char *cpu=apic+44+80*i;
        cpu[0]=11;cpu[1]=80;
        number(cpu+12,1,4);
        number(cpu+32,0x8010000,8);
        number(cpu+68,i,8);
    }
    unsigned char *dist=apic+204;
    dist[0]=12;dist[1]=24;dist[20]=2;
    number(dist+8,0x8000000,8);
    checksum(apic,228,9);
    unsigned char *fixed=table(fadt,"FACP",148);
    fixed[129]=3;
    checksum(fixed,148,9);
    unsigned char *pci=table(mcfg,"MCFG",60);
    number(pci+44,0x4010000000ULL,8);pci[55]=255;
    checksum(pci,60,9);
    struct acpi_platform p;
    assert(acpi_read_platform(0,map,NULL,&p));
    assert(p.cpu_count==2 && p.cpu[1]==1 && p.gic_version==2 && p.psci && p.hvc);
    assert(p.gicd==0x8000000 && p.gicc==0x8010000 && p.ecam==0x4010000000ULL && p.last_bus==255);
    memory[32]^=1;
    assert(!acpi_read_platform(0,map,NULL,&p));
    memory[32]^=1;
    number(apic+44+80+68,0,8);
    checksum(apic,228,9);
    assert(!acpi_read_platform(0,map,NULL,&p));
    number(apic+44+80+68,1,8);
    apic[45]=1;
    checksum(apic,228,9);
    assert(!acpi_read_platform(0,map,NULL,&p));
    apic[45]=80;
    checksum(apic,228,9);
    number(root+52,sizeof(memory)-8,8);
    checksum(root,60,9);
    assert(!acpi_read_platform(0,map,NULL,&p));
    puts("PASS: ACPI inventory, checksum, duplicate affinity, entry length and table range validation.");
    return 0;
}
