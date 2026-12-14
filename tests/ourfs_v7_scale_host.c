#include "host_assert.h"
#include "ourfs_v7.h"
#include "sha256.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { SECTOR=512,SMALL_BYTES=8*1024*1024,STREAM_BYTES=192*1024*1024,CHUNK=64*1024,FILES=10000 };
struct media { unsigned char *bytes;size_t size;uint64_t reads;unsigned steps,cut;bool dead; };
static struct ourfs_v7_mutation work;

static enum block_result read_sector(void *context,uint64_t lba,unsigned char *output)
{
    struct media *m=context;
    if (m->dead || lba>=m->size/SECTOR) { return BLOCK_IO; }
    ++m->reads;memcpy(output,m->bytes+lba*SECTOR,SECTOR);return BLOCK_OK;
}

static enum block_result step(struct media *m)
{
    if (m->dead || ++m->steps==m->cut) { m->dead=true;return BLOCK_IO; }
    return BLOCK_OK;
}

static enum block_result write_sector(void *context,uint64_t lba,const unsigned char *input)
{
    struct media *m=context;
    if (lba>=m->size/SECTOR || step(m)!=BLOCK_OK) { return BLOCK_IO; }
    memcpy(m->bytes+lba*SECTOR,input,SECTOR);return BLOCK_OK;
}

static enum block_result flush(void *context) { return step(context); }

static void prepare(struct media *m,struct block_device *device,struct ourfs_v7_volume *volume,size_t bytes,unsigned features)
{
    *m=(struct media){.bytes=calloc(1,bytes),.size=bytes};assert(m->bytes);
    *device=(struct block_device){.sectors=bytes/SECTOR,.capacity_known=true,.read=read_sector,
        .write=write_sector,.flush=flush,.context=m};
    assert(ourfs_v7_format(device,0,device->sectors,32,features)==FS_OK);
    assert(ourfs_v7_volume_open(volume,device,0)==FS_OK);
}

static void validate(const struct ourfs_v7_volume *v)
{
    size_t needed=ourfs_v7_workspace(v);
    void *workspace=malloc(needed);assert(needed && workspace);
    assert(ourfs_v7_validate(v,workspace,needed)==FS_OK);free(workspace);
}

static void reopen(struct media *m,struct block_device *d,struct ourfs_v7_volume *v)
{
    m->cut=m->steps=0;m->dead=false;
    assert(ourfs_v7_volume_open(v,d,0)==FS_OK);
    assert(ourfs_v7_replay(&v->journal)==FS_OK);
    assert(ourfs_v7_resume(v,&work)==FS_OK);
}

static void count_entry(const char *name,bool directory,size_t bytes,void *ctx)
{ assert(name[0]=='n' && !directory && !bytes);++*(unsigned *)ctx; }

static void entry_name(char path[40],unsigned n) { snprintf(path,40,"/many/n%05u",n); }

static void create_name(struct ourfs_v7_volume *v,unsigned n)
{
    char path[40];entry_name(path,n);
    assert(ourfs_v7_replace(v,&work,path,0,0,NULL,0,false)==FS_OK);
}

static void large_index(void)
{
    struct media m;struct block_device d;struct ourfs_v7_volume v;
    struct fs_metadata stat;
    prepare(&m,&d,&v,SMALL_BYTES,OURFS_V7_CHECKED|OURFS_V7_OWNERS);
    assert(ourfs_v7_mkdir(&v,&work,"/many")==FS_OK);
    for (unsigned n=0;n<1024;++n) { create_name(&v,n); }
    m.reads=0;assert(ourfs_v7_metadata(&v,"/many/n01023",&stat)==FS_OK);
    uint64_t before=m.reads;
    free(m.bytes);

    unsigned features=OURFS_V7_CHECKED|OURFS_V7_OWNERS|OURFS_V7_PATH_COW|OURFS_V7_LARGE_INDEX;
    prepare(&m,&d,&v,SMALL_BYTES,features);
    assert(ourfs_v7_mkdir(&v,&work,"/many")==FS_OK);
    assert(ourfs_v7_mkdir(&v,&work,"/other")==FS_OK);
    for (unsigned n=0;n<4461;++n) { create_name(&v,n); }
    assert(ourfs_v7_total_inodes(&v)==4464);
    unsigned char *baseline=malloc(m.size);assert(baseline);memcpy(baseline,m.bytes,m.size);
    for (unsigned cut=1;cut<=27;++cut) {
        memcpy(m.bytes,baseline,m.size);m.steps=0;m.cut=cut;
        enum fs_result r=ourfs_v7_replace(&v,&work,"/many/n04461",0,0,NULL,0,false);
        assert(r==FS_OK || r==FS_IO);
        reopen(&m,&d,&v);validate(&v);
        r=ourfs_v7_metadata(&v,"/many/n04461",&stat);
        assert(r==FS_NOT_FOUND || (r==FS_OK && stat.inode==4465));
    }
    memcpy(m.bytes,baseline,m.size);free(baseline);
    for (unsigned n=4461;n<FILES;++n) { create_name(&v,n); }
    reopen(&m,&d,&v);validate(&v);
    m.reads=0;assert(ourfs_v7_metadata(&v,"/many/n01023",&stat)==FS_OK);
    printf("PASS: indexed lookup read %llu sectors versus %llu for the legacy scan.\n",
           (unsigned long long)m.reads,(unsigned long long)before);
    assert(m.reads*8<before);
    unsigned listed=0,cursor=0;
    while (ourfs_v7_next(&v,"/many",&cursor,count_entry,&listed)==FS_OK) { }
    assert(listed==FILES);
    assert(ourfs_v7_mkdir(&v,&work,"/many/n09999")==FS_EXISTS);
    baseline=malloc(m.size);assert(baseline);memcpy(baseline,m.bytes,m.size);
    for (unsigned cut=1;cut<=13;++cut) {
        memcpy(m.bytes,baseline,m.size);m.steps=0;m.cut=cut;
        enum fs_result move=ourfs_v7_rename(&v,&work,"/many/n09999","/other/moved",false);
        assert(move==FS_OK || move==FS_IO);
        reopen(&m,&d,&v);validate(&v);
        bool old=ourfs_v7_metadata(&v,"/many/n09999",&stat)==FS_OK;
        assert(ourfs_v7_metadata(&v,"/other/moved",&stat)==(old ? FS_NOT_FOUND : FS_OK));
    }
    memcpy(m.bytes,baseline,m.size);free(baseline);
    assert(ourfs_v7_rename(&v,&work,"/many/n09999","/other/moved",false)==FS_OK);
    assert(ourfs_v7_metadata(&v,"/many/n09999",&stat)==FS_NOT_FOUND);
    assert(ourfs_v7_metadata(&v,"/other/moved",&stat)==FS_OK);
    unsigned high=ourfs_v7_total_inodes(&v);
    assert(ourfs_v7_unlink(&v,&work,"/other/moved",false)==FS_OK);
    for (unsigned n=FILES-1;n>FILES-64;) {
        char path[40];entry_name(path,--n);assert(ourfs_v7_unlink(&v,&work,path,false)==FS_OK);
    }
    assert(ourfs_v7_total_inodes(&v)<high);
    reopen(&m,&d,&v);validate(&v);
    puts("PASS: 10,000 indexed entries, readdir, cross-directory rename cuts, inode growth cuts and trailing block reclamation.");
    free(m.bytes);
}

static void snapshot_remove(void)
{
    struct media m;struct block_device d;struct ourfs_v7_volume v;struct fs_metadata stat;
    prepare(&m,&d,&v,SMALL_BYTES,OURFS_V7_CHECKED|OURFS_V7_OWNERS|OURFS_V7_PATH_COW|OURFS_V7_LARGE_INDEX);
    assert(ourfs_v7_mkdir(&v,&work,"/source")==FS_OK);
    for (unsigned n=0;n<27;++n) {
        char path[40];snprintf(path,sizeof(path),"/source/child%02u",n);
        assert(ourfs_v7_replace(&v,&work,path,4,0,"link",4,false)==FS_OK);
    }
    assert(ourfs_v7_snapshot(&v,&work,"/source","/snapshot")==FS_OK);
    assert(ourfs_v7_reflink(&v,&work,"/snapshot/child00","/survivor")==FS_OK);
    assert(ourfs_v7_replace(&v,&work,"/snapshot/child00",4,0,"edit",4,true)==FS_OK);
    validate(&v);
    unsigned char *baseline=malloc(m.size);assert(baseline);memcpy(baseline,m.bytes,m.size);
    for (unsigned cut=1;cut<=220;++cut) {
        memcpy(m.bytes,baseline,m.size);m.steps=0;m.cut=cut;
        enum fs_result r=ourfs_v7_snapshot_remove(&v,&work,"/snapshot");
        assert(r==FS_OK || r==FS_IO);
        reopen(&m,&d,&v);validate(&v);
        r=ourfs_v7_metadata(&v,"/snapshot",&stat);
        if (r==FS_OK) { assert(ourfs_v7_metadata(&v,"/snapshot/child26",&stat)==FS_OK); }
        else { assert(r==FS_NOT_FOUND); }
        unsigned char out[4];size_t n;
        assert(ourfs_v7_read(&v,"/survivor",0,out,4,&n)==FS_OK && n==4 && !memcmp(out,"link",4));
    }
    puts("PASS: 220 snapshot-removal cut points, atomic detach, resumed reclamation and intact live reflinks.");
    free(baseline);free(m.bytes);
}

static void streamed_file(void)
{
    struct media m;struct block_device d;struct ourfs_v7_volume v;
    prepare(&m,&d,&v,STREAM_BYTES,OURFS_V7_CHECKED|OURFS_V7_OWNERS|OURFS_V7_PATH_COW|OURFS_V7_LARGE_INDEX);
    static unsigned char chunk[CHUNK],observed[CHUNK];
    struct sha256 expected,actual;
    sha256_init(&expected);
    assert(ourfs_v7_replace(&v,&work,"/large",0,0,NULL,0,false)==FS_OK);
    for (unsigned off=0;off<OURFS_V7_WRITE_MAX;off+=CHUNK) {
        memset(chunk,(int)(1+(off/CHUNK)%251),sizeof(chunk));
        assert(ourfs_v7_replace(&v,&work,"/large",off+CHUNK,off,chunk,sizeof(chunk),true)==FS_OK);
        if (off==0) { memcpy(chunk+33,"patched",7); }
        sha256_update(&expected,chunk,sizeof(chunk));
    }
    assert(ourfs_v7_replace(&v,&work,"/large",OURFS_V7_WRITE_MAX,33,"patched",7,true)==FS_OK);
    for (unsigned cut=1;cut<=25;++cut) {
        m.steps=0;m.cut=cut;
        enum fs_result result=ourfs_v7_replace(&v,&work,"/large",OURFS_V7_WRITE_MAX,33,"updated",7,true);
        assert(result==FS_OK || result==FS_IO);
        reopen(&m,&d,&v);
        size_t count;
        assert(ourfs_v7_read(&v,"/large",33,observed,7,&count)==FS_OK && count==7 &&
               (!memcmp(observed,"patched",7) || !memcmp(observed,"updated",7)));
        assert(ourfs_v7_replace(&v,&work,"/large",OURFS_V7_WRITE_MAX,33,"patched",7,true)==FS_OK);
    }
    assert(ourfs_v7_replace(&v,&work,"/sparse",OURFS_V7_WRITE_MAX,OURFS_V7_WRITE_MAX-4,"tail",4,false)==FS_OK);
    assert(ourfs_v7_replace(&v,&work,"/sparse",OURFS_V7_WRITE_MAX-2,0,NULL,0,true)==FS_OK);
    assert(ourfs_v7_replace(&v,&work,"/sparse",OURFS_V7_WRITE_MAX,0,NULL,0,true)==FS_OK);
    reopen(&m,&d,&v);validate(&v);
    sha256_init(&actual);
    for (unsigned off=0;off<OURFS_V7_WRITE_MAX;off+=CHUNK) {
        size_t bytes;
        assert(ourfs_v7_read(&v,"/large",off,observed,sizeof(observed),&bytes)==FS_OK && bytes==sizeof(observed));
        sha256_update(&actual,observed,bytes);
    }
    unsigned char a[32],b[32];size_t bytes;
    sha256_final(&expected,a);sha256_final(&actual,b);assert(!memcmp(a,b,sizeof(a)));
    assert(ourfs_v7_read(&v,"/sparse",OURFS_V7_WRITE_MAX-4,observed,4,&bytes)==FS_OK && bytes==4 &&
           !memcmp(observed,"ta\0\0",4));
    unsigned middle=OURFS_V7_WRITE_MAX/2;
    assert(ourfs_v7_replace(&v,&work,"/large",middle,0,NULL,0,true)==FS_OK);
    assert(ourfs_v7_replace(&v,&work,"/large",OURFS_V7_WRITE_MAX,0,NULL,0,true)==FS_OK);
    assert(ourfs_v7_read(&v,"/large",middle,observed,sizeof(observed),&bytes)==FS_OK && bytes==sizeof(observed));
    memset(chunk,0,sizeof(chunk));assert(!memcmp(observed,chunk,sizeof(chunk)));
    validate(&v);
    puts("PASS: dense and sparse 128 MiB files, 25 positioned write cuts, truncate/regrow and reopened SHA-256.");
    free(m.bytes);
}

static void orphan_recovery(void)
{
    struct media m;struct block_device d;struct ourfs_v7_volume v;
    unsigned id,other;size_t bytes;char content[4];
    prepare(&m,&d,&v,SMALL_BYTES,OURFS_V7_CHECKED|OURFS_V7_PATH_COW|OURFS_V7_LARGE_INDEX);
    assert(ourfs_v7_replace(&v,&work,"/live",3,0,"old",3,false)==FS_OK);
    assert(ourfs_v7_file_id(&v,"/live",&id)==FS_OK);
    assert(ourfs_v7_unlink_open(&v,&work,"/live",false,true)==FS_OK);
    assert(ourfs_v7_file_id(&v,"/live",&other)==FS_NOT_FOUND);
    assert(ourfs_v7_replace(&v,&work,"/live",3,0,"new",3,false)==FS_OK);
    assert(ourfs_v7_file_id(&v,"/live",&other)==FS_OK && other!=id);
    assert(ourfs_v7_read_inode(&v,id,0,content,3,&bytes)==FS_OK && bytes==3 && !memcmp(content,"old",3));
    assert(ourfs_v7_patch_inode(&v,&work,id,3,2,"!",1)==FS_OK);
    validate(&v);
    struct ourfs_v7_space before,after;
    assert(ourfs_v7_space_info(&v,&before)==FS_OK);
    reopen(&m,&d,&v);
    assert(ourfs_v7_reap_all(&v,&work)==FS_OK);
    assert(ourfs_v7_reap_all(&v,&work)==FS_OK);
    assert(ourfs_v7_space_info(&v,&after)==FS_OK && after.allocated<before.allocated);
    assert(ourfs_v7_read(&v,"/live",0,content,3,&bytes)==FS_OK && bytes==3 && !memcmp(content,"new",3));
    validate(&v);
    puts("PASS: an open unlinked inode survives name reuse and is reclaimed after replay.");
    free(m.bytes);
}

int main(void)
{
    orphan_recovery();large_index();snapshot_remove();streamed_file();return 0;
}
