#include "native_dev.h"
#include "compress.h"
#include "crypto.h"
#include "ecdsa.h"
#include "elf_app.h"
#include "http_net.h"
#include "p256.h"
#include "package_format.h"
#include "sha256.h"

struct package_id { char name[PACKAGE_NAME_BYTES],version[PACKAGE_VERSION_BYTES]; };
struct member { char name[PACKAGE_PATH_BYTES],path[DEV_PATH]; };
struct release {
    struct package_id id,deps[PACKAGE_DEPS];
    struct member files[PACKAGE_FILES];
    unsigned file_count,dep_count,arch;
    bool has_arch;
};
struct catalog { struct release release[PACKAGE_RELEASES];unsigned count; };

static unsigned char raw[PACKAGE_CATALOG_MAX],packed[PACKAGE_CATALOG_MAX];

static void digest(const void *data,size_t size,unsigned char out[32])
{
    struct sha256 sum;
    sha256_init(&sum);
    sha256_update(&sum,data,size);
    sha256_final(&sum,out);
}

static void print_digest(const char *prefix,const unsigned char hash[32])
{
    static const char hex[]="0123456789abcdef";
    char line[66];
    for (unsigned i=0;i<32;++i) { line[2*i]=hex[hash[i]>>4];line[2*i+1]=hex[hash[i]&15]; }
    line[64]='\n';
    line[65]=0;
    uos_puts(prefix);
    uos_puts(line);
}

static bool private_mode(const char *path)
{
    struct uos_file_metadata info;
    return !uos_vfs_control(UOS_VFS_STAT,path,(uintptr_t)&info,0) &&
        (info.mode&0170077)==0100000 && info.links==1;
}

static bool random_scalar(unsigned char key[32])
{
    for (unsigned i=0;i<16;++i) {
        if (uos_random(key,32)) { break; }
        if (p256_scalar_valid(key)) { return true; }
    }
    crypto_wipe(key,32);
    return false;
}

static bool keygen(const char *path)
{
    unsigned char secret[32];
    if (!random_scalar(secret)) { return false; }
    int64_t mask=uos_call2(UOS_SYS_VFS_CONTROL,UOS_VFS_UMASK,077);
    int64_t fd=mask>=0 ? uos_open(path,UOS_WRITE|UOS_CREATE|UOS_EXCL) : mask;
    if (mask>=0) { (void)uos_call2(UOS_SYS_VFS_CONTROL,UOS_VFS_UMASK,(uint64_t)mask); }
    bool ok=false;
    if (fd>=0) {
        ok=private_mode(path) && uos_write_file(fd,secret,32)==32;
        if (uos_close(fd)) { ok=false; }
        if (!ok) { (void)uos_remove(path,0); }
    }
    crypto_wipe(secret,sizeof(secret));
    return ok;
}

static bool field(char *out,size_t cap,const char *in,unsigned kind)
{
    size_t length=strlen(in);
    if (!length || length>=cap) { return false; }
    for (size_t i=0;i<length;++i) {
        char ch=in[i];
        bool plain=(ch>='a' && ch<='z') || (ch>='0' && ch<='9') ||
            (kind==1 && ch>='A' && ch<='Z');
        if (!plain && !(i && (ch=='-' || ch=='_' || (kind && ch=='.') || (kind==1 && ch=='+')))) {
            return false;
        }
    }
    memcpy(out,in,length+1);
    return true;
}

static bool identity(struct package_id *id,const char *name,const char *version)
{ return field(id->name,sizeof(id->name),name,0) && field(id->version,sizeof(id->version),version,1); }

static bool unique_releases(const struct catalog *cat,bool v2)
{
    for (unsigned i=0;i<cat->count;++i) {
        for (unsigned j=0;j<i;++j) {
            if (!memcmp(&cat->release[i].id,&cat->release[j].id,sizeof(cat->release[i].id)) &&
                (!v2 || cat->release[i].arch==cat->release[j].arch)) {
                return false;
            }
        }
    }
    return true;
}

static bool manifest_line(struct catalog *cat,struct release **current,const struct app_args *args)
{
    const char *verb=args->bytes+args->offset[0];
    if (!args->count || *verb=='#') { return true; }
    struct release *r=*current;
    if (!strcmp(verb,"arch")) {
        if (!r || args->count!=2 || r->has_arch ||
            !package_arch_parse(args->bytes+args->offset[1],&r->arch)) { return false; }
        r->has_arch=true;
        return true;
    }
    if (!strcmp(verb,"package")) {
        if ((args->count!=3 && args->count!=4) || (r && !r->file_count) || cat->count==PACKAGE_RELEASES) {
            return false;
        }
        const char *first=args->bytes+args->offset[1],*second=args->bytes+args->offset[2];
        struct release *entry=&cat->release[cat->count];
        *entry=(struct release){.arch=PACKAGE_ARCH_ANY};
        if (!identity(&entry->id,first,second)) { return false; }
        if (args->count==4) {
            if (!package_arch_parse(args->bytes+args->offset[3],&entry->arch)) { return false; }
            entry->has_arch=true;
        }
        ++cat->count;
        *current=entry;
        return true;
    }
    if (!r || args->count!=3) { return false; }
    const char *first=args->bytes+args->offset[1],*second=args->bytes+args->offset[2];
    if (!strcmp(verb,"file")) {
        if (r->file_count==PACKAGE_FILES || !*second || strlen(second)>=DEV_PATH) { return false; }
        for (unsigned i=0;i<r->file_count;++i) { if (!strcmp(first,r->files[i].name)) { return false; } }
        struct member *member=&r->files[r->file_count++];
        strcpy(member->path,second);
        return field(member->name,sizeof(member->name),first,2);
    }
    if (!strcmp(verb,"requires")) {
        if (r->dep_count==PACKAGE_DEPS || !strcmp(first,r->id.name)) { return false; }
        for (unsigned i=0;i<r->dep_count;++i) { if (!strcmp(first,r->deps[i].name)) { return false; } }
        return identity(&r->deps[r->dep_count++],first,second);
    }
    return false;
}

static bool parse(struct catalog *cat,char *source)
{
    unsigned line=0;
    struct release *current=NULL;
    for (char *p=source;*p;) {
        ++line;
        char *end=strchr(p,'\n');
        if (end) { *end++=0; }
        size_t n=strlen(p);
        if (n && p[n-1]=='\r') { p[n-1]=0; }
        struct app_args args={0};
        const char *first=p+strspn(p," \t");
        if (*first && *first!='#' && (!app_args_parse(p,&args) || !manifest_line(cat,&current,&args))) {
            printf("pkgbuild: invalid manifest line %u\n",line);
            return false;
        }
        if (!end) { break; }
        p=end;
    }
    return current && current->file_count;
}

static bool sign_payload(const unsigned char key[32],const unsigned char public_key[64],
                         unsigned char *body,size_t bytes)
{
    unsigned char hash[32],der[72],nonce[32];
    digest(body,bytes,hash);
    size_t signature=0;
    for (unsigned i=0;i<8 && !signature;++i) {
        if (!random_scalar(nonce)) { break; }
        signature=ecdsa_p256_sign(key,nonce,hash,der);
    }
    crypto_wipe(nonce,sizeof(nonce));
    return signature && ecdsa_p256_decode_der(der,signature,body+bytes,body+bytes+32) &&
        ecdsa_p256_verify(public_key,hash,body+bytes,body+bytes+32);
}

static bool encode(const struct catalog *cat,const unsigned char key[32],size_t *size)
{
    bool v2=cat->count>PACKAGE_RELEASES_V1;
    for (unsigned i=0;i<cat->count;++i) { v2|=cat->release[i].has_arch; }
    if (!unique_releases(cat,v2)) {
        uos_puts("pkgbuild: duplicate package release entry\n");
        return false;
    }
    memset(raw,0,PACKAGE_HEADER_BYTES);
    memcpy(raw,v2 ? PACKAGE_MAGIC_V2 : PACKAGE_MAGIC,8);
    raw[8]=(unsigned char)cat->count;
    p256_generator(raw+16);
    if (!p256_multiply(key,raw+16,raw+16)) { return false; }
    size_t used=PACKAGE_HEADER_BYTES,max=sizeof(raw)-PACKAGE_SIGNATURE_BYTES;
    unsigned host=package_host_arch();
    for (unsigned i=0;i<cat->count;++i) {
        const struct release *r=&cat->release[i];
        size_t ids=sizeof(r->id)+(v2 ? 3u : 2u)+r->dep_count*sizeof(r->deps[0]);
        if (ids>max-used) { return false; }
        memcpy(raw+used,&r->id,sizeof(r->id));
        used+=sizeof(r->id);
        if (v2) { raw[used++]=(unsigned char)r->arch; }
        raw[used++]=(unsigned char)r->file_count;
        raw[used++]=(unsigned char)r->dep_count;
        memcpy(raw+used,r->deps,r->dep_count*sizeof(r->deps[0]));
        used+=r->dep_count*sizeof(r->deps[0]);
        for (unsigned j=0;j<r->file_count;++j) {
            const struct member *m=&r->files[j];
            size_t header=PACKAGE_PATH_BYTES+4+32;
            if (header>max-used) { return false; }
            unsigned char *payload=raw+used+header;
            size_t bytes,room=max-used-header;
            if (room>PACKAGE_MEMBER_MAX) { room=PACKAGE_MEMBER_MAX; }
            if (!dev_read(m->path,payload,room,&bytes) || (bytes==32 && crypto_equal(payload,key,32))) {
                printf("pkgbuild: unreadable or disallowed member %s\n",m->path);
                return false;
            }
            if (!strcmp(m->name,"main.elf")) {
                if (!v2 || r->arch==host || r->arch==PACKAGE_ARCH_ANY) {
                    struct app_image_plan image;
                    if (app_elf_plan(payload,bytes,&image)!=APP_ELF_OK) {
                        uos_puts("pkgbuild: invalid main.elf\n");
                        return false;
                    }
                } else {
                    uint16_t machine=0;
                    if (!app_elf_machine(payload,bytes,&machine) ||
                        machine!=package_arch_elf_machine(r->arch)) {
                        uos_puts("pkgbuild: main.elf machine mismatches declared arch\n");
                        return false;
                    }
                }
            }
            memcpy(raw+used,m->name,PACKAGE_PATH_BYTES);
            dev_le(raw+used+PACKAGE_PATH_BYTES,bytes,4);
            digest(payload,bytes,raw+used+PACKAGE_PATH_BYTES+4);
            used+=header+bytes;
        }
    }
    *size=used+PACKAGE_SIGNATURE_BYTES;
    return sign_payload(key,raw+16,raw,used);
}

static bool package_path(const char *path)
{
    size_t n=strlen(path);
    return dev_data_path(path) && n>5 && !strcmp(path+n-5,".opkg");
}

static bool build_package(const char *file,const char *keypath,const char *output)
{
    size_t bytes;
    char *source=dev_source(file,16384,&bytes);
    static struct catalog cat;
    memset(&cat,0,sizeof(cat));
    unsigned char secret[32];
    bool ok=source && parse(&cat,source) && private_mode(keypath) &&
        dev_read(keypath,secret,sizeof(secret),&bytes) && bytes==32 && p256_scalar_valid(secret) &&
        encode(&cat,secret,&bytes);
    crypto_wipe(secret,sizeof(secret));
    free(source);
    size_t stored;
    if (!ok || !gzip_pack(raw,bytes,packed,sizeof(packed),&stored) ||
        uos_replace(output,packed,stored)!=(int64_t)stored) { return false; }
    unsigned char hash[32];
    digest(raw+16,64,hash);
    print_digest("pkgtrust ",hash);
    digest(packed,stored,hash);
    print_digest("SHA-256 ",hash);
    printf("pkgbuild: signed %u release(s), %zu bytes on disk\n",cat.count,stored);
    return true;
}

static bool verified_package(const char *path,size_t *bytes,size_t *decoded_out)
{
    size_t decoded;
    if (!dev_read(path,packed,sizeof(packed),bytes) || !gzip_unpack(packed,*bytes,raw,sizeof(raw),&decoded) ||
        decoded<PACKAGE_HEADER_BYTES+PACKAGE_SIGNATURE_BYTES ||
        (memcmp(raw,PACKAGE_MAGIC,8) && memcmp(raw,PACKAGE_MAGIC_V2,8))) { return false; }
    unsigned char hash[32];
    digest(raw,decoded-PACKAGE_SIGNATURE_BYTES,hash);
    if (!ecdsa_p256_verify(raw+16,hash,raw+decoded-PACKAGE_SIGNATURE_BYTES,raw+decoded-32)) { return false; }
    if (decoded_out) { *decoded_out=decoded; }
    return true;
}

static bool inspect_package(const char *path)
{
    size_t bytes=0,decoded=0;
    if (!verified_package(path,&bytes,&decoded)) { return false; }
    bool v2=!memcmp(raw,PACKAGE_MAGIC_V2,8);
    unsigned limit=v2 ? PACKAGE_RELEASES : PACKAGE_RELEASES_V1,count=raw[8];
    if (!count || count>limit) { return false; }
    for (unsigned i=9;i<16;++i) { if (raw[i]) { return false; } }
    size_t pos=PACKAGE_HEADER_BYTES,end=decoded-PACKAGE_SIGNATURE_BYTES;
    printf("pkgbuild: %.8s %u release(s), %zu bytes on disk\n",(const char *)raw,count,bytes);
    for (unsigned i=0;i<count;++i) {
        size_t need=sizeof(struct package_id)+(v2 ? 3u : 2u);
        if (need>end-pos) { return false; }
        char name[PACKAGE_NAME_BYTES+1]={0},ver[PACKAGE_VERSION_BYTES+1]={0};
        memcpy(name,raw+pos,PACKAGE_NAME_BYTES);pos+=PACKAGE_NAME_BYTES;
        memcpy(ver,raw+pos,PACKAGE_VERSION_BYTES);pos+=PACKAGE_VERSION_BYTES;
        unsigned arch=v2 ? raw[pos++] : PACKAGE_ARCH_ANY;
        unsigned files=raw[pos++],deps=raw[pos++];
        const char *arch_name=package_arch_name(arch);
        if (!arch_name || !files || files>PACKAGE_FILES || deps>PACKAGE_DEPS) { return false; }
        if (deps*sizeof(struct package_id)>end-pos) { return false; }
        pos+=deps*sizeof(struct package_id);
        for (unsigned j=0;j<files;++j) {
            if (PACKAGE_PATH_BYTES+4u+32u>end-pos) { return false; }
            uint32_t mbytes=package_u32_le(raw+pos+PACKAGE_PATH_BYTES);
            pos+=PACKAGE_PATH_BYTES+4u+32u;
            if (mbytes>PACKAGE_MEMBER_MAX || mbytes>end-pos) { return false; }
            pos+=mbytes;
        }
        printf("  %s %s %s\n",name,ver,arch_name);
    }
    return pos==end;
}

static bool build_index(const char *catalog,const char *keypath,const char *output)
{
    size_t bytes,key_bytes;
    unsigned char secret[32]={0},index[PACKAGE_INDEX_BYTES]={0};
    bool ok=strcmp(catalog,output) && strcmp(keypath,output) && verified_package(catalog,&bytes,NULL) &&
        private_mode(keypath) && dev_read(keypath,secret,sizeof(secret),&key_bytes) &&
        key_bytes==sizeof(secret) && p256_scalar_valid(secret);
    if (ok) {
        memcpy(index,PACKAGE_INDEX_MAGIC,8);
        dev_le(index+PACKAGE_INDEX_LENGTH,bytes,8);
        digest(packed,bytes,index+PACKAGE_INDEX_DIGEST);
        p256_generator(index+PACKAGE_INDEX_KEY);
        ok=p256_multiply(secret,index+PACKAGE_INDEX_KEY,index+PACKAGE_INDEX_KEY) &&
            sign_payload(secret,index+PACKAGE_INDEX_KEY,index,PACKAGE_INDEX_HEADER);
    }
    crypto_wipe(secret,sizeof(secret));
    if (!ok || uos_replace(output,index,sizeof(index))!=sizeof(index)) { return false; }
    unsigned char hash[32];
    digest(index+PACKAGE_INDEX_KEY,64,hash);print_digest("pkgtrust ",hash);
    digest(index,sizeof(index),hash);print_digest("INDEX.SIG SHA-256 ",hash);
    return true;
}

static bool build_discover(const char *keypath,const char *output,unsigned argc,unsigned first_spec)
{
    unsigned count=argc-first_spec;
    if (!count || count>PACKAGE_DISCOVERY_MAX || !strcmp(keypath,output)) { return false; }
    unsigned char index[PACKAGE_DISCOVERY_BYTES_MAX]={0},secret[32]={0};
    memcpy(index,PACKAGE_INDEX_V2_MAGIC,8);
    index[8]=(unsigned char)count;
    size_t used=PACKAGE_DISCOVERY_HEADER;
    for (unsigned i=0;i<count;++i) {
        char spec[DEV_PATH*2];
        if (uos_arg(first_spec+i,spec,sizeof(spec))<=0) { return false; }
        char *c1=strchr(spec,':');
        char *c2=c1 ? strchr(c1+1,':') : NULL;
        if (!c1 || !c2) { return false; }
        *c1=0;*c2=0;
        const char *arch_str=spec,*http_path=c1+1,*file_path=c2+1;
        unsigned arch=0;
        size_t path_len=strlen(http_path),file_bytes=0;
        if (!package_arch_parse(arch_str,&arch) || !package_discovery_path_valid(http_path,PACKAGE_DISCOVERY_PATH) ||
            !strcmp(file_path,output) || !verified_package(file_path,&file_bytes,NULL) ||
            file_bytes<PACKAGE_HEADER_BYTES+PACKAGE_SIGNATURE_BYTES ||
            file_bytes>PACKAGE_CATALOG_MAX) { return false; }
        unsigned char *row=index+used;
        row[0]=(unsigned char)arch;
        row[1]=PACKAGE_DISCOVERY_KIND_CATALOG;
        package_put_u32_le(row+4,(uint32_t)file_bytes);
        digest(packed,file_bytes,row+8);
        memcpy(row+40,http_path,path_len);
        used+=PACKAGE_DISCOVERY_ROW;
    }
    size_t key_bytes=0;
    bool ok=private_mode(keypath) && dev_read(keypath,secret,sizeof(secret),&key_bytes) &&
        key_bytes==sizeof(secret) && p256_scalar_valid(secret);
    if (ok) {
        p256_generator(index+PACKAGE_DISCOVERY_KEY);
        ok=p256_multiply(secret,index+PACKAGE_DISCOVERY_KEY,index+PACKAGE_DISCOVERY_KEY) &&
            sign_payload(secret,index+PACKAGE_DISCOVERY_KEY,index,used);
    }
    crypto_wipe(secret,sizeof(secret));
    size_t total=used+PACKAGE_SIGNATURE_BYTES;
    if (!ok || uos_replace(output,index,total)!=(int64_t)total) { return false; }
    unsigned char hash[32];
    digest(index+PACKAGE_DISCOVERY_KEY,64,hash);print_digest("pkgtrust ",hash);
    digest(index,total,hash);print_digest("DISCOVER.SIG SHA-256 ",hash);
    return true;
}

static int64_t accept_client(uint64_t listener,int64_t deadline)
{
    while (uos_time_ms()<deadline) {
        int64_t result=uos_tcp_accept(listener);
        if (result!=UOS_EAGAIN) { return result; }
        result=uos_socket_wait(UOS_EVENT_TCP,listener,UOS_EVENT_READ,1000);
        if (result<0 && result!=UOS_ETIMEDOUT) { return result; }
    }
    return UOS_ETIMEDOUT;
}

static bool serve_files(unsigned port,unsigned count,char paths[][DEV_PATH])
{
    size_t sizes[4]={0};
    for (unsigned i=0;i<count;++i) {
        if (package_path(paths[i])) {
            if (!verified_package(paths[i],&sizes[i],NULL)) { return false; }
        } else if (!dev_read(paths[i],packed,sizeof(packed),&sizes[i]) ||
                   !((sizes[i]==PACKAGE_INDEX_BYTES && !memcmp(packed,PACKAGE_INDEX_MAGIC,8)) ||
                     package_discovery_select(packed,sizes[i],package_host_arch(),NULL))) {
            return false;
        }
    }
    int64_t listener=uos_tcp_listen((uint16_t)port);
    if (listener<0) { return false; }
    for (unsigned i=0;i<count;++i) {
        printf("pkgbuild: serving %s on port %u\n",strrchr(paths[i],'/'),port);
    }
    int64_t deadline=uos_time_ms()+60000;
    bool all_ok=true;
    for (unsigned served=0;served<count;++served) {
        int64_t client=accept_client((uint64_t)listener,deadline);
        if (client<0) { all_ok=false;break; }
        struct tls_net tcp={(uint64_t)client,deadline,0};
        struct http_net transport={&tcp,NULL};
        struct http1_io io=http_net_io(&transport);
        struct http1_message request;
        char header[192];
        int result=http1_headers(&io,&request,true);
        int hit=-1;
        if (result>0) {
            for (unsigned i=0;i<count;++i) {
                if (!strcmp(request.path,strrchr(paths[i],'/'))) { hit=(int)i;break; }
            }
        }
        size_t payload_bytes=0;
        if (hit>=0 && !dev_read(paths[hit],packed,sizeof(packed),&payload_bytes)) { hit=-1; }
        int n=hit>=0 ? snprintf(header,sizeof(header),
            "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",payload_bytes)
            : snprintf(header,sizeof(header),"HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
        bool sent=result>0 && n>0 && (size_t)n<sizeof(header) && io.write(io.context,header,(size_t)n) &&
            (hit<0 || io.write(io.context,packed,payload_bytes));
        if (sent) {
            (void)uos_tcp_shutdown_write((uint64_t)client);
            (void)uos_socket_wait(UOS_EVENT_TCP,(uint64_t)client,UOS_EVENT_FIN_ACK,2000);
        }
        (void)uos_tcp_close((uint64_t)client);
        if (!sent || hit<0) { all_ok=false;break; }
    }
    (void)uos_tcp_close((uint64_t)listener);
    return all_ok;
}

int app_main(void)
{
    char cmd[16],first[DEV_PATH],second[DEV_PATH],third[DEV_PATH];
    unsigned argc=uos_argc(),port;
    bool ok;
    if (argc>=3 && uos_arg(1,cmd,sizeof(cmd))>0 && uos_arg(2,first,sizeof(first))>0) {
        if (argc==3 && !strcmp(cmd,"keygen")) { ok=keygen(first); }
        else if (argc==3 && !strcmp(cmd,"inspect")) { ok=inspect_package(first); }
        else if (argc==5 && !strcmp(cmd,"build") && uos_arg(3,second,sizeof(second))>0 &&
                 uos_arg(4,third,sizeof(third))>0 && package_path(third)) {
            ok=build_package(first,second,third);
        } else if (argc==5 && !strcmp(cmd,"index") && uos_arg(3,second,sizeof(second))>0 &&
                   uos_arg(4,third,sizeof(third))>0 && dev_data_path(third)) {
            ok=build_index(first,second,third);
        } else if (argc>=5 && argc<=4+PACKAGE_DISCOVERY_MAX && !strcmp(cmd,"discover") &&
                   uos_arg(3,second,sizeof(second))>0 && dev_data_path(second)) {
            ok=build_discover(first,second,argc,4);
        } else if (argc>=4 && argc<=7 && !strcmp(cmd,"serve") && app_args_uint(first,65535,&port) && port) {
            char paths[4][DEV_PATH];
            bool valid=true;
            for (unsigned i=3;i<argc;++i) {
                if (uos_arg(i,paths[i-3],sizeof(paths[0]))<=0 ||
                    (!package_path(paths[i-3]) && !dev_data_path(paths[i-3]))) { valid=false;break; }
            }
            ok=valid && serve_files(port,argc-3,paths);
        } else { goto usage; }
        if (!ok) { printf("pkgbuild: %s failed\n",cmd); }
        return ok ? 0 : 1;
    }
usage:
    uos_puts("Usage: pkgbuild keygen PRIVATE-KEY | inspect FILE.opkg | build MANIFEST PRIVATE-KEY /data/FILE.opkg\n"
             "       pkgbuild index FILE.opkg PRIVATE-KEY /data/INDEX.SIG | discover PRIVATE-KEY /data/DISCOVER.SIG ARCH:PATH:FILE ...\n"
             "       pkgbuild serve PORT /data/FILE [...]\n");
    return 2;
}
