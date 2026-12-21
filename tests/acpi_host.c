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

static void pc_fixture(bool modern)
{
    memset(memory,0,sizeof(memory));
    const unsigned rsdt=64,apic_pos=144,fadt_pos=384,mcfg_pos=640,spcr_pos=832;
    const unsigned width=modern ? 8 : 4;
    memcpy(memory,"RSD PTR ",8);
    number(memory+16,rsdt,4);
    if (modern) {
        memory[15]=2;
        number(memory+20,36,4);number(memory+24,rsdt,8);
    }
    checksum(memory,20,8);
    if (modern) { checksum(memory,36,32); }
    const unsigned children[]={apic_pos,fadt_pos,mcfg_pos,spcr_pos};
    unsigned root_length=36+(modern ? 4 : 2)*width;
    unsigned char *root=table(rsdt,modern ? "XSDT" : "RSDT",root_length);
    for (unsigned i=0;i<(root_length-36)/width;++i) { number(root+36+i*width,children[i],width); }
    checksum(root,root_length,9);
    unsigned length=modern ? 98 : 72;
    unsigned char *apic=table(apic_pos,"APIC",length);
    number(apic+36,0xfee00000,4);apic[40]=1;
    unsigned char *cpu=apic+44,*io=apic+60;
    cpu[1]=8;cpu[3]=2;cpu[4]=1;
    cpu[9]=8;cpu[11]=7;cpu[12]=1;
    io[0]=1;io[1]=12;io[2]=3;
    number(io+4,0xfec00000,4);
    if (modern) {
        unsigned char *override=apic+72,*x2=apic+82;
        override[0]=2;override[1]=10;override[3]=4;override[4]=21;override[8]=15;
        x2[0]=9;x2[1]=16;
        number(x2+4,257,4);x2[8]=1;
    }
    checksum(apic,length,9);
    unsigned char *fixed=table(fadt_pos,"FACP",184);
    number(fixed+64,0x604,4);fixed[89]=2;
    number(fixed+56,0x600,4);fixed[88]=4;
    if (modern) {
        number(fixed+112,1u<<10,4);
        fixed[116]=1;fixed[117]=8;fixed[119]=1;number(fixed+120,0xcf9,8);fixed[128]=6;
    }
    checksum(fixed,184,9);
    unsigned char *pci=table(mcfg_pos,"MCFG",76);
    number(pci+44,0xe0000000,8);pci[55]=127;
    number(pci+60,0xf0000000,8);pci[68]=1;pci[70]=128;pci[71]=255;
    checksum(pci,76,9);
    unsigned char *spcr=table(spcr_pos,"SPCR",80);
    spcr[40]=1;spcr[41]=8;spcr[43]=1;number(spcr+44,0x3f8,8);
    checksum(spcr,80,9);
    struct acpi_pc p;
    assert(acpi_read_pc(0,map,NULL,&p));
    assert(p.cpu_count==(modern ? 3u : 2u) && p.cpu[0]==2 && p.cpu[1]==7 &&
           p.lapic==0xfee00000 && p.ioapic_count==1 && p.ioapic[0].address==0xfec00000 && p.legacy_pic);
    assert(p.pm1a.address==0x604 && p.pm1a.space==1);
    assert(p.pm1_event.address==0x600 && p.pm1_event.width==32 && p.fixed_power_button);
    if (modern) {
        assert(p.cpu[2]==257 && p.com1_gsi==21 && p.com1_flags==15 && p.pci_count==2);
        assert(p.pci[1].segment==1 && p.pci[1].first==128 && p.serial.address==0x3f8);
        assert(p.reset.address==0xcf9 && p.reset_value==6);
        number(pci+60,0xe0000000,8);pci[68]=0;pci[70]=127;
        checksum(pci,76,9);
        assert(!acpi_read_pc(0,map,NULL,&p));
    } else {
        assert(!p.pci_count && p.com1_gsi==4 && !p.serial.address && !p.reset.address);
        cpu[11]=2;
        checksum(apic,length,9);
        assert(!acpi_read_pc(0,map,NULL,&p));
    }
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
    pc_fixture(false);
    pc_fixture(true);
    puts("PASS: PC RSDT and XSDT inventory, APIC IDs, IRQ override, MCFG, SPCR, FADT and malformed records.");
    return 0;
}
