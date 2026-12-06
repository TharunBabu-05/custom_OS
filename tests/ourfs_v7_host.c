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
}
