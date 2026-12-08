#include "ourfs_v7.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

#define START UINT64_C(9000000)
#define HOME (START+OURFS_V7_LOG_SECTORS+32)
enum { TRACKED=OURFS_V7_LOG_SECTORS+2 };
struct media {
    unsigned char durable[TRACKED][OURFS_V7_SECTOR],cache[TRACKED][OURFS_V7_SECTOR];
    unsigned pending,steps,cut,survives;
    bool dead;
};
static unsigned slot(uint64_t lba)
{
    if (lba>=START && lba<START+OURFS_V7_LOG_SECTORS) { return (unsigned)(lba-START); }
    assert(lba==HOME || lba==HOME+1);
    return OURFS_V7_LOG_SECTORS+(unsigned)(lba-HOME);
}
static void persist(struct media *disk,unsigned mask)
{
    unsigned written=disk->pending&mask;
    for (unsigned i=0;i<TRACKED;++i) {
        if (written&(1u<<i)) { memcpy(disk->durable[i],disk->cache[i],OURFS_V7_SECTOR); }
    }
    disk->pending&=~written;
}
static enum block_result power_step(struct media *disk)
{
    if (disk->dead || ++disk->steps==disk->cut) {
        persist(disk,disk->survives);
        disk->dead=true;
        return BLOCK_IO;
    }
    return BLOCK_OK;
}
static enum block_result fetch(void *context,uint64_t lba,unsigned char *data)
{
    const struct media *disk=context;
    if (disk->dead) { return BLOCK_IO; }
    unsigned i=slot(lba);
    memcpy(data,disk->pending&(1u<<i) ? disk->cache[i] : disk->durable[i],OURFS_V7_SECTOR);
    return BLOCK_OK;
}
static enum block_result store(void *context,uint64_t lba,const unsigned char *data)
{
    struct media *disk=context;
    unsigned i=slot(lba);
    if (disk->dead) { return BLOCK_IO; }
    memcpy(disk->cache[i],data,OURFS_V7_SECTOR);
    disk->pending|=1u<<i;
    return power_step(disk);
}
static enum block_result drain(void *context)
{
    struct media *disk=context;
    enum block_result result=power_step(disk);
    if (result==BLOCK_OK) { persist(disk,~0u); }
    return result;
}
static void restart(struct media *disk)
{
    disk->pending=0;disk->dead=false;disk->steps=0;disk->cut=0;
}
static void seed(struct media *disk,unsigned cut,unsigned survives)
{
    *disk=(struct media){.cut=cut,.survives=survives};
    memset(disk->durable[slot(HOME)],17,OURFS_V7_SECTOR);
    memset(disk->durable[slot(HOME+1)],18,OURFS_V7_SECTOR);
}
static void verify_blocks(struct media *disk,const struct ourfs_v7_edit *changes,bool newer)
{
    unsigned char want[OURFS_V7_SECTOR];
    for (unsigned i=0;i<2;++i) {
        memset(want,17+i,sizeof(want));
        assert(!memcmp(newer ? changes[i].bytes : want,disk->durable[slot(HOME+i)],sizeof(want)));
    }
}
enum { VOL_SECTORS=16384,VOL_START=64,VOL_HOME=72 };
static unsigned char volume_disk[VOL_SECTORS][512];
static unsigned writes_until_cut;
static bool cut_enabled;
static enum block_result volume_read(void *unused,uint64_t lba,unsigned char *data)
{
    (void)unused;assert(lba<VOL_SECTORS);memcpy(data,volume_disk[lba],512);return BLOCK_OK;
}
static enum block_result volume_write(void *unused,uint64_t lba,const unsigned char *data)
{
    (void)unused;
    if (cut_enabled && !writes_until_cut--) { return BLOCK_IO; }
    assert(lba<VOL_SECTORS);memcpy(volume_disk[lba],data,512);return BLOCK_OK;
}
static enum block_result volume_flush(void *unused) { (void)unused;return BLOCK_OK; }
static void field(unsigned char *sector,unsigned offset,uint64_t value)
{
    for (unsigned i=0;i<8;++i) { sector[offset+i]=(unsigned char)(value>>(i*8)); }
}
static void volume_test(void)
{
    struct block_device device={.sectors=VOL_SECTORS,.capacity_known=true,.read=volume_read,
        .write=volume_write,.flush=volume_flush};
    struct ourfs_v7_volume volume;
    struct ourfs_v7_journal log={.device=&device,.home_first=VOL_HOME,
                                .home_count=VOL_SECTORS-VOL_HOME,.log_sectors=33};
    unsigned char *super=volume_disk[VOL_START];
    memcpy(super,"OUROSFV7",8);
    field(super,8,24);field(super,16,1);field(super,24,5);field(super,32,6);field(super,40,4);
    field(volume_disk[72],0,2);field(volume_disk[72],8,1);
    unsigned char *bitmap=volume_disk[104];
    bitmap[0]=0x3f;
    unsigned char scratch[64];
    assert(ourfs_v7_volume_open(&volume,&device,VOL_START)==FS_OK);
    assert(ourfs_v7_validate(&volume,scratch,sizeof(scratch))==FS_OK);
    struct ourfs_v7_edit edits[16]={0};
    for (unsigned i=0;i<16;++i) { edits[i].lba=140+i; }
    edits[0].lba=104;
    edits[0].bytes[0]=0xff;edits[0].bytes[1]=0x03;
    edits[1].lba=80;field(edits[1].bytes,0,1);field(edits[1].bytes,8,1);
    field(edits[1].bytes,16,8192);field(edits[1].bytes,24,6);memcpy(edits[1].bytes+32,"work",5);
    edits[2].lba=112;field(edits[2].bytes,0,7);field(edits[2].bytes,8,1);
    field(edits[2].bytes,24,8);field(edits[2].bytes,32,1);
    edits[3].lba=120;field(edits[3].bytes,8,1);field(edits[3].bytes,16,1);
    field(edits[3].bytes,24,9);field(edits[3].bytes,32,1);
    cut_enabled=true;writes_until_cut=20;
    assert(ourfs_v7_commit(&log,edits,16)==FS_IO);
    cut_enabled=false;
    assert(ourfs_v7_replay(&log)==FS_OK);
    assert(ourfs_v7_validate(&volume,scratch,sizeof(scratch))==FS_OK);
    uint64_t high_block=UINT64_C(1)<<20;
    field(volume_disk[80],16,(high_block+1)*4096);
    field(volume_disk[120],16,high_block);
    memcpy(volume_disk[136],"high",4);
    assert(ourfs_v7_validate(&volume,scratch,sizeof(scratch))==FS_OK);
    char payload[4];size_t got=0;
    assert(ourfs_v7_read(&volume,"/work",high_block*4096,payload,sizeof(payload),&got)==FS_OK);
    assert(got==sizeof(payload) && !memcmp(payload,"high",4));
    assert(ourfs_v7_read(&volume,"/work",high_block*4096-4,payload,sizeof(payload),&got)==FS_OK);
    assert(got==sizeof(payload) && !memcmp(payload,"\0\0\0\0",4));
    field(volume_disk[80],16,8192);
    field(volume_disk[120],16,1);
    bitmap[1]^=4;
    assert(ourfs_v7_validate(&volume,scratch,sizeof(scratch))==FS_CORRUPT);
    bitmap[1]^=4;
    field(volume_disk[120],24,8);
    assert(ourfs_v7_validate(&volume,scratch,sizeof(scratch))==FS_CORRUPT);
    field(volume_disk[120],24,9);
    field(volume_disk[80],8,3);
    assert(ourfs_v7_validate(&volume,scratch,sizeof(scratch))==FS_CORRUPT);
    puts("PASS: expanded WAL replay, inode reachability, sparse reads past 4 GiB, duplicate ownership and bitmap verification.");
}

static void checked_volume_test(void)
{
    static struct ourfs_v7_mutation work;
    static unsigned char baseline[sizeof(volume_disk)];
    struct block_device device={.sectors=VOL_SECTORS,.capacity_known=true,
        .read=volume_read,.write=volume_write,.flush=volume_flush};
    memset(volume_disk,0,sizeof(volume_disk));
    unsigned char *super=volume_disk[VOL_START];
    memcpy(super,"OUROSFV7",8);
    const uint64_t fields[]={24,5,11,12,6,8,25,OURFS_V7_CHECKED};
    for (unsigned i=0;i<sizeof(fields)/sizeof(*fields);++i) { field(super,(i+1)*8,fields[i]); }
    field(volume_disk[104],0,2);field(volume_disk[104],8,1);
    volume_disk[152][0]=255;volume_disk[152][1]=15;
    struct ourfs_v7_volume v;
    unsigned char validation[64],data[8];size_t got;
    assert(ourfs_v7_volume_open(&v,&device,VOL_START)==FS_OK);
    assert(ourfs_v7_mkdir(&v,&work,"/parent")==FS_OK);
    assert(ourfs_v7_replace(&v,&work,"/parent/file",4100,4094,"before",6,false)==FS_OK);
    assert(ourfs_v7_reflink(&v,&work,"/parent/file","/clone")==FS_OK);
    assert(ourfs_v7_validate(&v,validation,sizeof(validation))==FS_OK);
    assert(volume_disk[152][1]==127);
    memcpy(baseline,volume_disk,sizeof(baseline));
    unsigned scenarios=0;
    for (unsigned cut=0;cut<32;++cut) {
        memcpy(volume_disk,baseline,sizeof(baseline));
        cut_enabled=true;writes_until_cut=cut;
        enum fs_result result=ourfs_v7_replace(&v,&work,"/parent/file",4102,4094,"after!",6,true);
        cut_enabled=false;
        assert(result==FS_OK || result==FS_IO);
        bool pending;
        assert(ourfs_v7_check(&v.journal,&pending)==FS_OK);
        if (pending) {
            cut_enabled=true;writes_until_cut=1;
            assert(ourfs_v7_replay(&v.journal)==FS_IO);
            cut_enabled=false;
            ++scenarios;
        }
        assert(ourfs_v7_replay(&v.journal)==FS_OK);
        assert(ourfs_v7_validate(&v,validation,sizeof(validation))==FS_OK);
        assert(ourfs_v7_read(&v,"/clone",4094,data,sizeof(data),&got)==FS_OK);
        assert(got==6 && !memcmp(data,"before",6));
        assert(ourfs_v7_read(&v,"/parent/file",4094,data,sizeof(data),&got)==FS_OK);
        assert((got==6 && !memcmp(data,"before",6)) || (got==8 && !memcmp(data,"after!\0\0",8)));
        ++scenarios;
    }
    assert(scenarios>32);
    assert(ourfs_v7_rename(&v,&work,"/parent/file","/parent/new",false)==FS_OK);
    assert(ourfs_v7_unlink(&v,&work,"/parent",true)==FS_NOT_EMPTY);
    assert(ourfs_v7_replace(&v,&work,"/parent/new",3,0,"end",3,true)==FS_OK);
    assert(ourfs_v7_unlink(&v,&work,"/parent/new",false)==FS_OK);
    assert(ourfs_v7_unlink(&v,&work,"/parent",true)==FS_OK);
    assert(ourfs_v7_validate(&v,validation,sizeof(validation))==FS_OK);
    volume_disk[168][100]^=1; /* Block 13 belongs to the surviving clone. */
    assert(ourfs_v7_read(&v,"/clone",0,data,1,&got)==FS_CORRUPT);
    assert(ourfs_v7_validate(&v,validation,sizeof(validation))==FS_CORRUPT);
    volume_disk[168][100]^=1;
    assert(ourfs_v7_unlink(&v,&work,"/clone",false)==FS_OK);
    assert(ourfs_v7_validate(&v,validation,sizeof(validation))==FS_OK);
    assert(volume_disk[152][1]==15);
    printf("PASS: checked v7 mutations, reflink CoW, block SHA-256 and %u commit/replay interruption outcomes.\n",scenarios);

    memcpy(volume_disk,baseline,sizeof(volume_disk));
    for (unsigned cut=0;cut<7;++cut) {
        memcpy(volume_disk,baseline,sizeof(volume_disk));
        cut_enabled=true;writes_until_cut=cut;
        enum fs_result result=ourfs_v7_snapshot(&v,&work,"/parent","/snapshot");
        cut_enabled=false;
        assert(result==FS_OK || result==FS_IO);
        assert(ourfs_v7_replay(&v.journal)==FS_OK);
        assert(ourfs_v7_validate(&v,validation,sizeof(validation))==FS_OK);
        bool directory;uint64_t bytes;
        result=ourfs_v7_stat(&v,"/snapshot",&directory,&bytes);
        if (result==FS_OK) {
            assert(directory);
            assert(ourfs_v7_read(&v,"/snapshot/file",4094,data,sizeof(data),&got)==FS_OK);
            assert(got==6 && !memcmp(data,"before",6));
        } else { assert(result==FS_NOT_FOUND); }
        assert(volume_disk[152][1]==127);
    }
    assert(ourfs_v7_replace(&v,&work,"/parent/file",3,0,"end",3,false)==FS_OK);
    assert(ourfs_v7_read(&v,"/snapshot/file",4094,data,sizeof(data),&got)==FS_OK);
    assert(got==6 && !memcmp(data,"before",6));
    puts("PASS: v7 snapshot publication is atomic across seven interruption points and shares the original extent leaf.");
}

static void chained_extents(void)
{
    static struct ourfs_v7_mutation work;
    static unsigned char source[OURFS_V7_WRITE_MAX];
    const struct block_device device={.sectors=VOL_SECTORS,.capacity_known=true,
        .read=volume_read,.write=volume_write,.flush=volume_flush};
    memset(volume_disk,0,sizeof(volume_disk));
    unsigned char *super=volume_disk[VOL_START];
    memcpy(super,"OUROSFV7",8);
    const uint64_t fields[]={(VOL_SECTORS-VOL_START)/8,5,11,12,6,8,25,OURFS_V7_CHECKED};
    for (unsigned i=0;i<sizeof(fields)/sizeof(*fields);++i) { field(super,(i+1)*8,fields[i]); }
    field(volume_disk[104],0,2);field(volume_disk[104],8,1);
    volume_disk[152][0]=255;volume_disk[152][1]=15;
    struct ourfs_v7_volume v;
    unsigned char validation[1024],chunk[4097];
    size_t got;
    for (size_t at=0;at<sizeof(source);++at) { source[at]=(unsigned char)(at%251); }
    assert(ourfs_v7_volume_open(&v,&device,VOL_START)==FS_OK);
    assert(ourfs_v7_replace(&v,&work,"/large",sizeof(source),0,source,sizeof(source),false)==FS_OK);
    assert(ourfs_v7_validate(&v,validation,sizeof(validation))==FS_OK);
    assert(ourfs_v7_reflink(&v,&work,"/large","/clone")==FS_OK);
    assert(ourfs_v7_validate(&v,validation,sizeof(validation))==FS_OK);
    assert(ourfs_v7_replace(&v,&work,"/large",1,0,"x",1,false)==FS_OK);
    for (size_t at=0;at<sizeof(source);at+=got) {
        assert(ourfs_v7_read(&v,"/clone",at,chunk,sizeof(chunk),&got)==FS_OK && got);
        assert(!memcmp(chunk,source+at,got));
    }
    assert(ourfs_v7_unlink(&v,&work,"/clone",false)==FS_OK);
    assert(ourfs_v7_unlink(&v,&work,"/large",false)==FS_OK);
    assert(ourfs_v7_validate(&v,validation,sizeof(validation))==FS_OK);
    assert(volume_disk[152][1]==15);
    puts("PASS: checked v7 published a 2 MiB extent chain, retained its reflink, and reclaimed every block.");
}

static void ownership(void)
{
    static struct ourfs_v7_mutation work;
    struct block_device device={.sectors=VOL_SECTORS,.capacity_known=true,
        .read=volume_read,.write=volume_write,.flush=volume_flush};
    memset(volume_disk,0,sizeof(volume_disk));
    unsigned char *super=volume_disk[VOL_START];
    memcpy(super,"OUROSFV7",8);
    const uint64_t fields[]={24,5,11,12,6,8,25,OURFS_V7_CHECKED|OURFS_V7_OWNERS};
    for (unsigned i=0;i<sizeof(fields)/sizeof(*fields);++i) { field(super,(i+1)*8,fields[i]); }
    field(volume_disk[104],0,2);field(volume_disk[104],8,1);
    volume_disk[152][0]=255;volume_disk[152][1]=15;
    struct ourfs_v7_volume v;
    assert(ourfs_v7_volume_open(&v,&device,VOL_START)==FS_OK);
    v.uid=70001;v.gid=80001;v.umask=0077;
    assert(ourfs_v7_mkdir(&v,&work,"/private")==FS_OK);
    assert(ourfs_v7_replace(&v,&work,"/private/item",4,0,"data",4,false)==FS_OK);
    assert(ourfs_v7_chmod(&v,&work,"/private/item",0640)==FS_OK);
    assert(ourfs_v7_rename(&v,&work,"/private/item","/private/renamed",false)==FS_OK);
    v.uid=0;
    assert(ourfs_v7_snapshot(&v,&work,"/private","/copy")==FS_OK);
    assert(ourfs_v7_volume_open(&v,&device,VOL_START)==FS_OK);
    unsigned char workspace[64],data[4];size_t got;
    assert(ourfs_v7_validate(&v,workspace,sizeof(workspace))==FS_OK);
    struct fs_metadata info;
    assert(ourfs_v7_metadata(&v,"/copy/renamed",&info)==FS_OK);
    assert(info.uid==70001 && info.gid==80001 && info.mode==(FS_MODE_FILE|0640));
    v.uid=70002;v.gid=80001;
    assert(ourfs_v7_read(&v,"/private/renamed",0,data,sizeof(data),&got)==FS_ACCESS);
    assert(ourfs_v7_unlink(&v,&work,"/private/renamed",false)==FS_ACCESS);
    assert(ourfs_v7_rename(&v,&work,"/private/renamed","/stolen",false)==FS_ACCESS);
    v.uid=70001;
    assert(ourfs_v7_chmod(&v,&work,"/private",0750)==FS_OK);
    v.uid=70002;
    assert(ourfs_v7_read(&v,"/private/renamed",0,data,sizeof(data),&got)==FS_OK && got==4);
    assert(!memcmp(data,"data",4));
    assert(ourfs_v7_replace(&v,&work,"/private/renamed",1,0,"x",1,false)==FS_ACCESS);
    assert(ourfs_v7_chmod(&v,&work,"/private/renamed",0777)==FS_ACCESS);
    assert(ourfs_v7_unlink(&v,&work,"/private/renamed",false)==FS_ACCESS);
    puts("PASS: v7 ownership, mode, umask, snapshot inheritance, remount and credential denials.");
}

int main(void)
{
    static struct media disk;
    struct block_device block={.sectors=HOME+2,.capacity_known=true,.read=fetch,.write=store,.flush=drain,.context=&disk};
    struct ourfs_v7_journal log={.device=&block,.start=START,.home_first=HOME,.home_count=2};
    struct ourfs_v7_edit changes[2]={{.lba=HOME},{.lba=HOME+1}};
    memset(changes[0].bytes,31,sizeof(changes[0].bytes));memset(changes[1].bytes,32,sizeof(changes[1].bytes));
    bool committed;
    unsigned scenarios=0;
    const unsigned important[]={0,1,2,OURFS_V7_LOG_SECTORS,OURFS_V7_LOG_SECTORS+1};
    for (unsigned bits=0;bits<(1u<<(sizeof(important)/sizeof(*important)));++bits) {
        unsigned mask=0;
        for (unsigned i=0;i<sizeof(important)/sizeof(*important);++i) {
            if (bits&(1u<<i)) { mask|=1u<<important[i]; }
        }
        for (unsigned cut=1;cut<=10;++cut) {
            seed(&disk,cut,mask);
            assert(ourfs_v7_commit(&log,changes,2)==FS_IO);
            restart(&disk);
            assert(ourfs_v7_check(&log,&committed)==FS_OK);
            bool newer=committed || disk.durable[slot(HOME)][0]==31;
            if (committed) {
                assert(ourfs_v7_commit(&log,changes,2)==FS_BUSY);
                struct media at_restart=disk;
                for (unsigned second=1;second<=5;++second) {
                    disk=at_restart;disk.cut=second;
                    assert(ourfs_v7_replay(&log)==FS_IO);
                    restart(&disk);
                    assert(ourfs_v7_replay(&log)==FS_OK);
                    verify_blocks(&disk,changes,true);++scenarios;
                }
                disk=at_restart;
            }
            assert(ourfs_v7_replay(&log)==FS_OK);
            assert(ourfs_v7_check(&log,&committed)==FS_OK && !committed);
            verify_blocks(&disk,changes,newer);++scenarios;
        }
    }
    seed(&disk,6,0);
    assert(ourfs_v7_commit(&log,changes,2)==FS_IO);
    restart(&disk);
    assert(ourfs_v7_check(&log,&committed)==FS_OK && committed);
    disk.durable[2][20]^=1;
    assert(ourfs_v7_check(&log,&committed)==FS_CORRUPT);
    assert(ourfs_v7_replay(&log)==FS_CORRUPT);
    verify_blocks(&disk,changes,false);

    seed(&disk,0,0);
    changes[1].lba=HOME;
    assert(ourfs_v7_commit(&log,changes,2)==FS_BAD_ARGUMENT && !disk.steps);
    changes[1].lba=START;
    assert(ourfs_v7_commit(&log,changes,2)==FS_BAD_ARGUMENT && !disk.steps);
    changes[1].lba=HOME+1;
    assert(ourfs_v7_commit(&log,changes,2)==FS_OK);
    verify_blocks(&disk,changes,true);
    printf("PASS: v7 journal preserved atomic updates across %u commit/replay interruptions above 4 GiB.\n",scenarios);
    puts("PASS: read-only check, corruption refusal, journal reuse, and destination validation.");
    volume_test();
    checked_volume_test();
    chained_extents();
    ownership();
}
