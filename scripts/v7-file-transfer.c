/* Streaming host transport for logical OurFS backups. Paths and payloads are hex. */
#include "ourfs_v7.h"
#include "sha256.h"
#include <fcntl.h>
#include <io.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

enum { CHUNK=OURFS_V7_BLOCK_SECTORS*OURFS_V7_SECTOR };
static const char digits[]="0123456789abcdef";

static bool seek_sector(FILE *file,uint64_t lba)
{ return lba<=INT64_MAX/512 && !_fseeki64(file,(int64_t)lba*512,SEEK_SET); }
static enum block_result read_sector(void *file,uint64_t lba,unsigned char *bytes)
{ return seek_sector(file,lba) && fread(bytes,1,512,file)==512 ? BLOCK_OK : BLOCK_IO; }
static enum block_result write_sector(void *file,uint64_t lba,const unsigned char *bytes)
{ return seek_sector(file,lba) && fwrite(bytes,1,512,file)==512 ? BLOCK_OK : BLOCK_IO; }
static enum block_result sync_file(void *file)
{ return !fflush(file) && !_commit(_fileno(file)) ? BLOCK_OK : BLOCK_IO; }

static void hex(const void *data,size_t length)
{
    const unsigned char *bytes=data;
    for (size_t i=0;i<length;++i) {
        putchar(digits[bytes[i]>>4]);putchar(digits[bytes[i]&15]);
    }
}
static bool unhex(const char *hexdata,void *output,size_t length)
{
    unsigned char *bytes=output;
    for (size_t i=0;i<length;++i) {
        const char *hi=strchr(digits,hexdata[2*i]),*lo=strchr(digits,hexdata[2*i+1]);
        if (!hi || !lo || !*hi || !*lo) { return false; }
        bytes[i]=(unsigned char)((hi-digits)*16+(lo-digits));
    }
    return true;
}

static bool validate(const struct ourfs_v7_volume *volume)
{
    bool pending;
    if (ourfs_v7_check(&volume->journal,&pending)!=FS_OK || pending) {
        fputs("v7 transfer requires a clean journal. Check and recover a copy first.\n",stderr);
        return false;
    }
    size_t size=ourfs_v7_workspace(volume);
    void *workspace=size && size<=256*1024*1024 ? malloc(size) : NULL;
    bool ok=workspace && ourfs_v7_validate(volume,workspace,size)==FS_OK;
    free(workspace);
    return ok;
}

static bool export_entry(const struct ourfs_v7_volume *,const char *,bool);
struct listing { const struct ourfs_v7_volume *volume;const char *path;bool ok; };
static void export_child(const char *name,bool directory,size_t size,void *context)
{
    (void)size;
    struct listing *list=context;
    if (!list->ok) { return; }
    char path[RAMFS_PATH_MAX];
    int n=snprintf(path,sizeof(path),"%s/%s",list->path[1] ? list->path : "",name);
    list->ok=n>0 && (size_t)n<sizeof(path) && export_entry(list->volume,path,directory);
}

static bool export_entry(const struct ourfs_v7_volume *volume,const char *path,bool directory)
{
    struct fs_metadata info;
    if (ourfs_v7_metadata(volume,path,&info)!=FS_OK || info.links!=1) { return false; }
    printf("%c %u %u %u %llu ",directory ? 'D' : 'F',info.mode&07777,info.uid,info.gid,
           (unsigned long long)(directory ? 0 : info.bytes));
    hex(path,strlen(path));putchar('\n');
    if (directory) {
        struct listing list={volume,path,true};
        return ourfs_v7_list(volume,path,export_child,&list)==FS_OK && list.ok;
    }
    struct sha256 hash;
    sha256_init(&hash);
    for (uint64_t at=0;at<info.bytes;at+=CHUNK) {
        unsigned char buffer[CHUNK];
        size_t length;
        bool allocated;
        if (ourfs_v7_read_block(volume,(unsigned)info.inode,at,buffer,&length,&allocated)!=FS_OK ||
            length!=(info.bytes-at<CHUNK ? info.bytes-at : CHUNK)) { return false; }
        sha256_update(&hash,buffer,length);
        if (allocated) {
            printf("B %llu ",(unsigned long long)at);hex(buffer,length);putchar('\n');
        }
    }
    unsigned char digest[32];sha256_final(&hash,digest);
    printf("H ");hex(digest,sizeof(digest));putchar('\n');
    return !ferror(stdout);
}

static bool metadata(const struct ourfs_v7_volume *volume,struct ourfs_v7_mutation *work,
                     const char *path,unsigned mode,unsigned uid,unsigned gid)
{
    return ourfs_v7_chown(volume,work,path,uid,gid)==FS_OK &&
           ourfs_v7_chmod(volume,work,path,mode)==FS_OK;
}

static bool restore_entries(const struct ourfs_v7_volume *volume,struct ourfs_v7_mutation *work)
{
    char line[2*CHUNK+80],path[RAMFS_PATH_MAX]={0};
    unsigned mode=0,uid=0,gid=0,id=0;
    unsigned long long size=0,next=0;
    bool root=false;
    while (fgets(line,sizeof(line),stdin)) {
        size_t count=strlen(line);
        if (!count || line[count-1]!='\n') { return false; }
        line[--count]=0;
        if (line[0]=='H') {
            unsigned char digest[32];
            if (!id || count!=66 || line[1]!=' ' || !unhex(line+2,digest,sizeof(digest)) ||
                !metadata(volume,work,path,mode,uid,gid)) { return false; }
            id=0;
        } else if (line[0]=='B') {
            unsigned long long offset;
            int head=0;
            if (!id || sscanf(line,"B %llu %n",&offset,&head)!=1 || !head ||
                offset<next || offset>=size || offset%CHUNK) { return false; }
            size_t bytes=size-offset<CHUNK ? (size_t)(size-offset) : CHUNK;
            unsigned char buffer[CHUNK];
            if (count!=(size_t)head+2*bytes || !unhex(line+head,buffer,bytes) ||
                ourfs_v7_patch_inode(volume,work,id,(uint32_t)size,(uint32_t)offset,buffer,bytes)!=FS_OK) {
                return false;
            }
            next=offset+bytes;
        } else {
            char type;
            int head=0;
            if (id || sscanf(line,"%c %u %u %u %llu %n",&type,&mode,&uid,&gid,&size,&head)!=5 ||
                !head || (type!='D' && type!='F') || mode>07777 ||
                size>ourfs_v7_write_limit(volume) || (type=='D' && size)) { return false; }
            size_t chars=count-(size_t)head,bytes=chars/2;
            if (!bytes || chars%2 || bytes>=sizeof(path) || !unhex(line+head,path,bytes) ||
                memchr(path,0,bytes) || path[0]!='/') { return false; }
            path[bytes]=0;
            if (!root) {
                if (strcmp(path,"/") || type!='D') { return false; }
                root=true;
            } else {
                bool directory;
                uint64_t present;
                if (ourfs_v7_stat(volume,path,&directory,&present)!=FS_NOT_FOUND) { return false; }
                if (type=='D') {
                    if (ourfs_v7_mkdir(volume,work,path)!=FS_OK) { return false; }
                } else if (ourfs_v7_replace(volume,work,path,size,0,NULL,0,false)!=FS_OK ||
                           ourfs_v7_file_id(volume,path,&id)!=FS_OK) { return false; }
            }
            next=0;
            if (type=='D' && !metadata(volume,work,path,mode,uid,gid)) { return false; }
        }
    }
    return root && !id && !ferror(stdin);
}

int main(int argc,char **argv)
{
    bool restore=argc==5 && !strcmp(argv[1],"restore");
    if (argc!=5 || (!restore && strcmp(argv[1],"export"))) { return 2; }
    char *end;
    uint64_t first=strtoull(argv[3],&end,10);
    if (*end || !first) { return 2; }
    uint64_t sectors=strtoull(argv[4],&end,10);
    if (*end || !sectors || sectors>UINT64_MAX-first) { return 2; }
    FILE *image=fopen(argv[2],restore ? "r+b" : "rb");
    if (!image) { perror(argv[2]);return 1; }
    struct _stat64 info;
    struct block_device device={.context=image,.sectors=first+sectors,.capacity_known=true,.read=read_sector,
        .write=restore ? write_sector : NULL,.flush=restore ? sync_file : NULL};
    struct ourfs_v7_volume volume;
    (void)_setmode(_fileno(stdin),_O_BINARY);
    (void)_setmode(_fileno(stdout),_O_BINARY);
    bool ok=!_fstat64(_fileno(image),&info) && (info.st_mode&_S_IFMT)==_S_IFREG &&
        info.st_size>0 && device.sectors<=(uint64_t)info.st_size/512;
    if (restore && ok) {
        ok=ourfs_v7_format(&device,first,sectors,32,OURFS_V7_CHECKED|OURFS_V7_OWNERS|
                            OURFS_V7_PATH_COW|OURFS_V7_LARGE_INDEX)==FS_OK;
    }
    ok=ok && ourfs_v7_volume_open(&volume,&device,first)==FS_OK && validate(&volume);
    if (ok && restore) {
        struct ourfs_v7_mutation *work=malloc(sizeof(*work));
        ok=work && restore_entries(&volume,work) && validate(&volume);
        free(work);
    } else if (ok) {
        ok=export_entry(&volume,"/",true) && !fflush(stdout);
    }
    if (fclose(image)) { ok=false; }
    if (!ok) { fputs("Could not transfer the v7 namespace and payload.\n",stderr); }
    return ok ? 0 : 1;
}
