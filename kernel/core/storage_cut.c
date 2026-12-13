#include "storage_cut.h"
#include "console.h"
#include "cpu.h"
#include "crypto.h"
#include "heap.h"
#include "ourfs_v7.h"
#include "sha256.h"

enum { CUT_FIRST=2048, CUT_SECTORS=2048 };
static const char media_magic[]="OUROS-PI5-CUT-V1";
static const char marker[]="OurOS spare transport recovery test\n";
static const char target[]="/cut.bin";

struct cut_io {
    const struct block_device *raw;
    uint64_t header,home;
    bool published,durable,stopped;
};

static uint32_t little32(const unsigned char *p)
{ return p[0]|(uint32_t)p[1]<<8|(uint32_t)p[2]<<16|(uint32_t)p[3]<<24; }

static enum block_result cut_read(void *context,uint64_t lba,unsigned char *sector)
{ return block_read(((struct cut_io *)context)->raw,lba,sector); }

static enum block_result cut_write(void *context,uint64_t lba,const unsigned char *sector)
{
    struct cut_io *io=context;
    if (lba<CUT_FIRST || io->stopped) { return BLOCK_RANGE; }
    if (io->durable && lba>=io->home) { io->stopped=true;return BLOCK_IO; }
    enum block_result result=block_write(io->raw,lba,sector);
    if (result==BLOCK_OK && lba==io->header) { io->published=true; }
    return result;
}

static enum block_result cut_flush(void *context)
{
    struct cut_io *io=context;
    if (io->stopped) { return BLOCK_IO; }
    enum block_result result=block_flush(io->raw);
    if (result==BLOCK_OK && io->published) { io->durable=true; }
    return result;
}

static bool fixture_open(const struct block_device *device,struct ourfs_v7_volume *volume)
{
    unsigned char bytes[OURFS_V7_SECTOR];
    static const unsigned char empty_partitions[48];
    size_t got;
    return device->capacity_known && device->sectors>=CUT_FIRST+CUT_SECTORS && device->write && device->flush &&
        block_read(device,0,bytes)==BLOCK_OK && crypto_equal(bytes,media_magic,sizeof(media_magic)) &&
        bytes[510]==0x55 && bytes[511]==0xaa && bytes[450]==0xda &&
        little32(bytes+454)==CUT_FIRST && little32(bytes+458)==CUT_SECTORS &&
        crypto_equal(bytes+462,empty_partitions,sizeof(empty_partitions)) &&
        ourfs_v7_volume_open(volume,device,CUT_FIRST)==FS_OK &&
        volume->blocks==CUT_SECTORS/OURFS_V7_BLOCK_SECTORS && (volume->features&OURFS_V7_CHECKED) &&
        ourfs_v7_read(volume,"/cut-fixture",0,bytes,sizeof(bytes),&got)==FS_OK &&
        got==sizeof(marker)-1 && crypto_equal(bytes,marker,got);
}

static void print_hash(const char *medium,const char *status,const unsigned char *data,size_t size)
{
    static const char hex[]="0123456789abcdef";
    unsigned char digest[32];struct sha256 hash;
    sha256_init(&hash);sha256_update(&hash,data,size);sha256_final(&hash,digest);
    console_write(status);console_write(medium);console_write(" sha256=");
    for (unsigned i=0;i<sizeof(digest);++i) { console_putc(hex[digest[i]>>4]);console_putc(hex[digest[i]&15]); }
    console_write("\n");
}

bool storage_cut_test(const struct block_device *raw,const char *medium,bool recover)
{
    struct cut_io io={.raw=raw};
    const struct block_device bounded={.name=medium,.sectors=CUT_FIRST+CUT_SECTORS,.capacity_known=true,
        .context=&io,.read=cut_read,.write=cut_write,.flush=cut_flush};
    struct ourfs_v7_volume volume;
    if (!raw->capacity_known || raw->sectors<bounded.sectors || !raw->write || !raw->flush ||
        !fixture_open(&bounded,&volume)) {
        console_write("Storage cut refused: marked spare OurFS v7 fixture required.\n");return false;
    }
    bool pending;
    if (ourfs_v7_check(&volume.journal,&pending)!=FS_OK) {
        console_write("FAIL: storage cut fixture has an invalid journal.\n");return false;
    }
    unsigned char data[4096];
    for (unsigned i=0;i<sizeof(data);++i) { data[i]=(unsigned char)(i*29u+7u); }
    if (recover) {
        unsigned char readback[sizeof(data)];
        size_t bytes,need=ourfs_v7_workspace(&volume);
        void *workspace=need ? kmalloc(need) : NULL;
        bool ok=workspace && ourfs_v7_replay(&volume.journal)==FS_OK && fixture_open(&bounded,&volume) &&
            ourfs_v7_validate(&volume,workspace,need)==FS_OK &&
            ourfs_v7_read(&volume,target,0,readback,sizeof(readback),&bytes)==FS_OK &&
            bytes==sizeof(data) && crypto_equal(data,readback,bytes);
        if (workspace) { (void)kfree(workspace); }
        if (!ok) { console_write("FAIL: storage cut journal recovery or payload verification.\n");return false; }
        print_hash(medium,pending ? "PASS: storage cut replayed " : "PASS: storage cut retained ",readback,bytes);
        return true;
    }
    bool directory;uint64_t size;
    if (pending || ourfs_v7_stat(&volume,target,&directory,&size)!=FS_NOT_FOUND) {
        console_write("Storage cut refused: use a freshly prepared spare fixture.\n");return false;
    }
    struct ourfs_v7_mutation *work=kmalloc(sizeof(*work));
    if (!work) { console_write("FAIL: no storage cut workspace.\n");return false; }
    io.header=volume.journal.start;
    io.home=volume.journal.home_first;
    enum fs_result result=ourfs_v7_replace(&volume,work,target,sizeof(data),0,data,sizeof(data),false);
    (void)kfree(work);
    if (result!=FS_IO || !io.stopped || ourfs_v7_check(&volume.journal,&pending)!=FS_OK || !pending) {
        console_write("FAIL: storage cut did not reach the durable redo checkpoint.\n");return false;
    }
    print_hash(medium,"CUT READY: ",data,sizeof(data));
    console_write("Committed journal flushed. Disconnect power now.\n");
    cpu_halt();
    __builtin_unreachable();
}
