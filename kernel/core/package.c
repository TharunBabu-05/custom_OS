#include "package.h"
#include "console.h"
#include "crypto.h"
#include "compress.h"
#include "ecdsa.h"
#include "elf_app.h"
#include "heap.h"
#include "memory.h"
#include "mmu.h"
#include "package_format.h"
#include "process.h"
#include "user_abi.h"
#include "sha256.h"
#include "sdk_caps.h"
#include "trust_time.h"
#include "vfs.h"
#include "namespace.h"
#include "security_audit.h"

enum { NAMES=PACKAGE_NAME_BYTES, VERSIONS=PACKAGE_VERSION_BYTES, PATHS=PACKAGE_PATH_BYTES,
       FILES=PACKAGE_FILES, DEPS=PACKAGE_DEPS, ACTIVE=4, CATALOG=PACKAGE_RELEASES,
       MAX_REPOSITORY=PACKAGE_CATALOG_MAX };
struct identity { char name[NAMES],version[VERSIONS]; };
struct member { char name[PATHS];uint32_t bytes;unsigned char digest[32]; };
struct release {
    struct identity id,deps[DEPS];
    struct member files[FILES];
    unsigned char file_count,dep_count,slot;
};
struct provenance { unsigned char signer[32],catalog[32]; };
struct registry {
    char magic[8];
    struct release apps[ACTIVE];
    struct provenance origins[ACTIVE];
};
struct bundle { struct release release;const unsigned char *payload[FILES];unsigned char arch; };
struct catalog { struct bundle bundles[CATALOG];unsigned count;struct provenance origin; };
struct cursor { const unsigned char *p;size_t remaining; };
struct selection { const struct release *release;const struct bundle *bundle;bool ready; };
struct plan { struct selection selected[ACTIVE];unsigned order[ACTIVE],count,ordered; };
static const char root[]="/data/.pkg", index_path[]="/data/.pkg/index",
                  trust_path[]="/data/.pkg/trust", catalog_path[]="/data/.pkg/catalog",
                  next_index[]="/data/.pkg/index.next",
                  rollback_path[]="/data/.pkg/rollback",
                  next_rollback[]="/data/.pkg/rollback.next",rotation_path[]="/data/.pkg/rotation";
struct rollback_table {
    char magic[8];
    struct release prev[ACTIVE];
    struct provenance origins[ACTIVE];
};
static struct {
    bool valid;
    struct identity target;
    unsigned char plan_id[32],catalog_hash[32],index_hash[32];
} last_plan;
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
static unsigned install_cut;
static bool freshness_cut;
#endif
static bool package_checkpoint(unsigned boundary)
{
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
    if (install_cut==boundary) {
        console_write("Package cut point ");console_u64(boundary);console_write("\n");
        return true;
    }
#else
    (void)boundary;
#endif
    return false;
}
enum { TRUST_PINS=4 };
struct pkg_trust_file {
    char magic[8];
    uint32_t version,count;
    uint64_t epoch;
    unsigned char pins[TRUST_PINS][32];
};
_Static_assert(sizeof(struct pkg_trust_file)==152,"trust store layout");
static unsigned char anchors[TRUST_PINS][32];
static unsigned anchor_count;
static uint64_t trust_epoch;
static bool trust_loaded,trust_persisted;
static struct { char directory[RAMFS_PATH_MAX];unsigned refs; } library_pins[16];

static size_t length(const char *s) { size_t n=0;while (s[n]) { ++n; }return n; }
static bool same(const char *a,const char *b) { while (*a && *a==*b) { ++a;++b; }return *a==*b; }
static char *append(char *to,const char *from) { while (*from) { *to++=*from++; }*to=0;return to; }
static void copy(void *to,const void *from,size_t n)
{
    unsigned char *a=to;const unsigned char *b=from;
    while (n--) { *a++=*b++; }
}
static void digest(const void *p,size_t n,unsigned char out[32])
{
    struct sha256 sum;sha256_init(&sum);sha256_update(&sum,p,n);sha256_final(&sum,out);
}
static bool label(const char *value,size_t cap,bool version)
{
    if (!value[0]) { return false; }
    for (size_t i=0;i<cap;++i) {
        char c=value[i];
        if (!c) { return true; }
        bool alnum=(c>='a' && c<='z') || (c>='0' && c<='9');
        if (version) { alnum|=c>='A' && c<='Z'; }
        if (!alnum && !(i && (c=='-' || c=='_' || (version && (c=='.' || c=='+'))))) { return false; }
    }
    return false;
}
static bool filename(const char *value)
{
    if (!value[0]) { return false; }
    for (unsigned i=0;i<PATHS;++i) {
        char c=value[i];
        if (!c) { return true; }
        bool alnum=(c>='a' && c<='z') || (c>='0' && c<='9');
        if (!alnum && !(i && (c=='-' || c=='_' || c=='.'))) { return false; }
    }
    return false;
}
static bool valid_id(const struct identity *id)
{ return label(id->name,sizeof(id->name),false) && label(id->version,sizeof(id->version),true); }
static bool same_id(const struct identity *a,const struct identity *b)
{ return same(a->name,b->name) && same(a->version,b->version); }
static bool valid_release(const struct release *r)
{
    if (!valid_id(&r->id) || !r->file_count || r->file_count>FILES || r->dep_count>DEPS) { return false; }
    for (unsigned i=0;i<r->file_count;++i) {
        if (!filename(r->files[i].name) || r->files[i].bytes>PACKAGE_MEMBER_MAX_V2) { return false; }
        for (unsigned j=0;j<i;++j) { if (same(r->files[i].name,r->files[j].name)) { return false; } }
    }
    for (unsigned i=0;i<r->dep_count;++i) {
        if (!valid_id(&r->deps[i]) || same(r->id.name,r->deps[i].name)) { return false; }
        for (unsigned j=0;j<i;++j) { if (same(r->deps[i].name,r->deps[j].name)) { return false; } }
    }
    return true;
}
static const unsigned char *take(struct cursor *c,size_t n)
{
    if (n>c->remaining) { return NULL; }
    const unsigned char *p=c->p;c->p+=n;c->remaining-=n;return p;
}
static uint32_t little32(const unsigned char *p)
{ return (uint32_t)p[0]|(uint32_t)p[1]<<8|(uint32_t)p[2]<<16|(uint32_t)p[3]<<24; }
static unsigned anchor_index(const unsigned char pin[32])
{
    for (unsigned i=0;i<anchor_count;++i) { if (crypto_equal(anchors[i],pin,32)) { return i; } }
    return anchor_count;
}
static bool trusted_signature(const unsigned char *key,const unsigned char *body,size_t bytes,
                              const unsigned char *signature)
{
    unsigned char hash[32];
    digest(key,64,hash);
    if (anchor_index(hash)==anchor_count) { return false; }
    digest(body,bytes,hash);
    return ecdsa_p256_verify(key,hash,signature,signature+32);
}
static enum fs_result ensure_trust_loaded(void);

bool package_signature_trusted(const unsigned char key[64],const void *body,size_t bytes,
                               const unsigned char signature[64])
{
    if (!key || !body || !signature || ensure_trust_loaded()!=FS_OK) { return false; }
    return trusted_signature(key,body,bytes,signature);
}
static enum fs_result data_writable_volume(struct vfs_volume_info *out)
{
    struct vfs_volume_info volume={0};
    enum fs_result result=vfs_data_mounted() ? vfs_volume_info("/data",&volume) : FS_NOT_READY;
    if (result!=FS_OK) { return result; }
    if (volume.version!=5 && volume.version!=7) { return FS_UNSUPPORTED; }
    if (volume.flags&VFS_READONLY) { return FS_READ_ONLY; }
    if (out) { *out=volume; }
    return FS_OK;
}
static void set_private_mode(const char *path,unsigned mode)
{
    enum fs_result r=vfs_chmod(path,mode);
    (void)r;
}
static enum fs_result ensure_trust_loaded(void)
{
    if (!vfs_data_mounted()) { trust_loaded=false;trust_persisted=false;return FS_OK; }
    if (trust_loaded) { return FS_OK; }
    vfs_package_edit(true);
    uint32_t size=0;size_t bytes=0;
    struct pkg_trust_file store={0};
    enum fs_result result=vfs_file_size(trust_path,&size);
    if (result==FS_OK) {
        if (size!=sizeof(store)) { result=FS_CORRUPT; }
        else { result=vfs_read(trust_path,0,&store,sizeof(store),&bytes); }
    }
    vfs_package_edit(false);
    if (result==FS_NOT_FOUND) { trust_loaded=true;trust_persisted=false;return FS_OK; }
    if (result!=FS_OK) { return result; }
    if (bytes!=sizeof(store) || !crypto_equal(store.magic,"OUROSTR1",8) ||
        store.version!=1 || store.count>TRUST_PINS) { return FS_CORRUPT; }
    unsigned char zero[32]={0};
    for (unsigned i=0;i<store.count;++i) {
        for (unsigned j=0;j<i;++j) {
            if (crypto_equal(store.pins[i],store.pins[j],32)) { return FS_CORRUPT; }
        }
    }
    for (unsigned i=store.count;i<TRUST_PINS;++i) {
        if (!crypto_equal(store.pins[i],zero,32)) { return FS_CORRUPT; }
    }
    crypto_wipe(anchors,sizeof(anchors));
    for (unsigned i=0;i<store.count;++i) { copy(anchors[i],store.pins[i],32); }
    anchor_count=store.count;
    trust_epoch=store.epoch;
    trust_loaded=true;trust_persisted=true;
    return FS_OK;
}
static enum fs_result save_trust_store(void)
{
    enum fs_result result=data_writable_volume(NULL);
    if (result!=FS_OK) { return result; }
    struct pkg_trust_file store={.magic={'O','U','R','O','S','T','R','1'},.version=1,
        .count=anchor_count,.epoch=trust_epoch};
    for (unsigned i=0;i<anchor_count;++i) { copy(store.pins[i],anchors[i],32); }
    vfs_package_edit(true);
    result=vfs_mkdir(root);
    if (result==FS_OK || result==FS_EXISTS) {
        set_private_mode(root,0700);
        result=vfs_write(trust_path,&store,sizeof(store));
        if (result==FS_OK) { set_private_mode(trust_path,0600);result=vfs_data_sync(); }
    }
    vfs_package_edit(false);
    crypto_wipe(&store,sizeof(store));
    if (result==FS_OK) { trust_loaded=true;trust_persisted=true; }
    return result;
}
struct fresh_record { char magic[8];uint64_t sequence,expires;unsigned char metadata[32],catalog[32]; };
static const char fresh_path[]="/data/.pkg/freshness";
static enum fs_result read_fresh(struct fresh_record *current)
{
    if (!vfs_data_mounted()) { *current=(struct fresh_record){0};return FS_OK; }
    size_t got=0;uint32_t size;
    vfs_package_edit(true);
    enum fs_result r=vfs_file_size(fresh_path,&size);
    if (r==FS_OK) { r=vfs_read(fresh_path,0,current,sizeof(*current),&got); }
    vfs_package_edit(false);
    if (r==FS_NOT_FOUND) { *current=(struct fresh_record){0};return FS_OK; }
    if (r==FS_OK && (got!=sizeof(*current) || size!=sizeof(*current) ||
        !crypto_equal(current->magic,"OUROSFRS",8) || !current->sequence || !current->expires)) { return FS_CORRUPT; }
    return r;
}
static enum fs_result save_fresh(const struct fresh_record *record)
{
    enum fs_result r=data_writable_volume(NULL);
    if (r!=FS_OK) { return r; }
    vfs_package_edit(true);
    r=vfs_mkdir(root);
    if (r==FS_OK || r==FS_EXISTS) {
        set_private_mode(root,0700);
        r=vfs_write(fresh_path,record,sizeof(*record));
        if (r==FS_OK) { set_private_mode(fresh_path,0600);r=vfs_data_sync(); }
    }
    vfs_package_edit(false);return r;
}
static enum fs_result verify_index(const char *path,const unsigned char *body,uint32_t bytes,struct fresh_record *next)
{
    unsigned char index[PACKAGE_DISCOVERY_BYTES_MAX],hash[32];
    uint32_t size;
    size_t read;
    enum fs_result result=vfs_file_size(path,&size);
    if (result!=FS_OK) { return result; }
    if (size!=PACKAGE_INDEX_BYTES &&
        (size<PACKAGE_DISCOVERY_HEADER+PACKAGE_SIGNATURE_BYTES || size>sizeof(index))) {
        return FS_CORRUPT;
    }
    result=vfs_read(path,0,index,size,&read);
    if (result!=FS_OK) { return result; }
    if (read!=size) { return FS_IO; }
    digest(body,bytes,hash);
    struct fresh_record previous;
    result=read_fresh(&previous);
    if (result!=FS_OK) { return result; }
    if (size==PACKAGE_FRESH_BYTES && crypto_equal(index,PACKAGE_FRESH_MAGIC,8)) {
        struct utc_sample now;
        if (system_utc(&now)!=UTC_OK || !package_fresh_valid(index,size,package_host_arch(),now.seconds) ||
            package_u32_le(index+40)!=bytes || !crypto_equal(index+48,hash,32) ||
            !trusted_signature(index+80,index,PACKAGE_FRESH_BODY,index+PACKAGE_FRESH_BODY)) { return FS_ACCESS; }
        *next=(struct fresh_record){.magic={'O','U','R','O','S','F','R','S'},.sequence=package_u64_le(index+16),
            .expires=package_u64_le(index+32)};
        digest(index,PACKAGE_FRESH_BODY,next->metadata);copy(next->catalog,hash,32);
        if (next->sequence<previous.sequence || (next->sequence==previous.sequence &&
            !crypto_equal(next->metadata,previous.metadata,32))) { return FS_ACCESS; }
        if (next->sequence==previous.sequence) { next->sequence=0; }
        return FS_OK;
    }
    if (previous.sequence) { return FS_ACCESS; }
    if (size==PACKAGE_INDEX_BYTES && crypto_equal(index,PACKAGE_INDEX_MAGIC,8)) {
        if (little32(index+PACKAGE_INDEX_LENGTH)!=bytes || little32(index+PACKAGE_INDEX_LENGTH+4) ||
            !crypto_equal(hash,index+PACKAGE_INDEX_DIGEST,32) ||
            !trusted_signature(index+PACKAGE_INDEX_KEY,index,PACKAGE_INDEX_HEADER,index+PACKAGE_INDEX_HEADER)) {
            return FS_CORRUPT;
        }
        return FS_OK;
    }
    if (!package_discovery_select(index,size,package_host_arch(),NULL)) { return FS_CORRUPT; }
    size_t signed_len=size-PACKAGE_SIGNATURE_BYTES;
    if (!trusted_signature(index+PACKAGE_DISCOVERY_KEY,index,signed_len,index+signed_len)) { return FS_CORRUPT; }
    unsigned host=package_host_arch();
    bool saw_host=false,saw_any=false,matched_host=false,matched_any=false,matched_foreign=false;
    for (unsigned i=0;i<index[8];++i) {
        const unsigned char *row=index+PACKAGE_DISCOVERY_HEADER+(size_t)i*PACKAGE_DISCOVERY_ROW;
        uint32_t row_bytes=package_u32_le(row+4);
        unsigned row_arch=row[0];
        bool same_body=row_bytes==bytes && crypto_equal(hash,row+8,32);
        if (row_arch==host) { saw_host=true;matched_host|=same_body; }
        else if (row_arch==PACKAGE_ARCH_ANY) { saw_any=true;matched_any|=same_body; }
        else { matched_foreign|=same_body; }
    }
    if (matched_host || (!saw_host && matched_any)) { return FS_OK; }
    return (matched_foreign || (!saw_host && !saw_any)) ? FS_UNSUPPORTED : FS_CORRUPT;
}
static bool verified_catalog(const unsigned char *raw,size_t bytes,struct catalog *repo)
{
    if (bytes<PACKAGE_HEADER_BYTES+PACKAGE_SIGNATURE_BYTES) { return false; }
    bool v1=crypto_equal(raw,PACKAGE_MAGIC,8),v2=crypto_equal(raw,PACKAGE_MAGIC_V2,8);
    unsigned limit=v2 ? CATALOG : PACKAGE_RELEASES_V1;
    if ((!v1 && !v2) || !raw[8] || raw[8]>limit) { return false; }
    for (unsigned i=9;i<16;++i) { if (raw[i]) { return false; } }
    unsigned char hash[32];
    size_t signed_bytes=bytes-PACKAGE_SIGNATURE_BYTES;
    if (!trusted_signature(raw+16,raw,signed_bytes,raw+signed_bytes)) { return false; }
    struct cursor c={raw+PACKAGE_HEADER_BYTES,signed_bytes-PACKAGE_HEADER_BYTES};
    unsigned host=package_host_arch();
    repo->count=raw[8];
    digest(raw+16,64,repo->origin.signer);
    digest(raw,bytes,repo->origin.catalog);
    for (unsigned i=0;i<repo->count;++i) {
        struct bundle *b=&repo->bundles[i];struct release *r=&b->release;
        size_t meta=v2 ? 3u : 2u;
        const unsigned char *p=take(&c,sizeof(r->id)+meta);
        if (!p) { return false; }
        copy(&r->id,p,sizeof(r->id));
        if (v2) {
            b->arch=p[sizeof(r->id)];
            r->file_count=p[sizeof(r->id)+1];
            r->dep_count=p[sizeof(r->id)+2];
            if (b->arch>PACKAGE_ARCH_MAX) { return false; }
        } else {
            b->arch=PACKAGE_ARCH_ANY;
            r->file_count=p[sizeof(r->id)];
            r->dep_count=p[sizeof(r->id)+1];
        }
        if (!valid_id(&r->id) || !r->file_count || r->file_count>FILES || r->dep_count>DEPS) { return false; }
        for (unsigned j=0;j<i;++j) {
            if (same_id(&r->id,&repo->bundles[j].release.id) &&
                (!v2 || b->arch==repo->bundles[j].arch)) { return false; }
        }
        p=take(&c,r->dep_count*sizeof(r->deps[0]));
        if (!p) { return false; }
        copy(r->deps,p,r->dep_count*sizeof(r->deps[0]));
        for (unsigned j=0;j<r->file_count;++j) {
            struct member *member=&r->files[j];
            p=take(&c,PATHS+4+32);
            if (!p) { return false; }
            copy(member->name,p,PATHS);member->bytes=little32(p+PATHS);copy(member->digest,p+PATHS+4,32);
            if (!filename(member->name) || member->bytes>(v2 ? PACKAGE_MEMBER_MAX_V2 : PACKAGE_MEMBER_MAX)) { return false; }
            b->payload[j]=take(&c,member->bytes);
            if (!b->payload[j]) { return false; }
            digest(b->payload[j],member->bytes,hash);
            if (!crypto_equal(hash,member->digest,32)) { return false; }
            if (same(member->name,"main.elf")) {
                if (!v2 || b->arch==host || b->arch==PACKAGE_ARCH_ANY) {
                    struct app_image_plan image;
                    if (app_elf_plan(b->payload[j],member->bytes,&image)!=APP_ELF_OK) { return false; }
                } else {
                    uint16_t machine=0;
                    if (!app_elf_machine(b->payload[j],member->bytes,&machine) ||
                        machine!=package_arch_elf_machine(b->arch)) { return false; }
                }
            }
        }
        if (!valid_release(r)) { return false; }
    }
    return c.remaining==0;
}
static int find(const struct registry *state,const char *name)
{
    for (unsigned i=0;i<ACTIVE;++i) { if (state->apps[i].slot && same(name,state->apps[i].id.name)) { return (int)i; } }
    return -1;
}
static bool dependencies(const struct registry *state)
{
    unsigned pending=0,ready=0;
    for (unsigned i=0;i<ACTIVE;++i) {
        const struct release *r=&state->apps[i];
        if (!r->slot) { continue; }
        pending|=1u<<i;
        for (unsigned j=0;j<r->dep_count;++j) {
            int found=find(state,r->deps[j].name);
            if (found<0 || !same_id(&r->deps[j],&state->apps[found].id)) { return false; }
        }
    }
    while (pending) {
        unsigned before=pending;
        for (unsigned i=0;i<ACTIVE;++i) {
            if (!(pending&(1u<<i))) { continue; }
            const struct release *r=&state->apps[i];
            bool satisfied=true;
            for (unsigned j=0;j<r->dep_count;++j) {
                int dep=find(state,r->deps[j].name);
                if (!(ready&(1u<<(unsigned)dep))) { satisfied=false;break; }
            }
            if (satisfied) { pending&=~(1u<<i);ready|=1u<<i; }
        }
        if (pending==before) { return false; }
    }
    return true;
}
static enum fs_result load_registry(struct registry *state)
{
    *state=(struct registry){.magic={'O','U','R','O','S','P','K','2'}};
    uint32_t size;enum fs_result result=vfs_file_size(index_path,&size);
    if (result==FS_NOT_FOUND) { return FS_OK; }
    if (result!=FS_OK) { return result; }
    bool legacy=size==offsetof(struct registry,origins);
    if (!legacy && size!=sizeof(*state)) { return FS_CORRUPT; }
    size_t bytes;
    result=vfs_read(index_path,0,state,size,&bytes);
    if (result!=FS_OK) { return result; }
    if (bytes!=size || !crypto_equal(state->magic,legacy ? "OUROSPK1" : "OUROSPK2",8)) { return FS_CORRUPT; }
    state->magic[7]='2';
    for (unsigned i=0;i<ACTIVE;++i) {
        const struct release *r=&state->apps[i];
        if (r->slot && (r->slot>2 || !valid_release(r))) { return FS_CORRUPT; }
    }
    for (unsigned i=0;i<ACTIVE;++i) {
        const struct release *r=&state->apps[i];
        if (r->slot && find(state,r->id.name)!=(int)i) { return FS_CORRUPT; }
    }
    return dependencies(state) ? FS_OK : FS_CORRUPT;
}
static enum fs_result load_rollback(struct rollback_table *rb,bool *exists_out)
{
    *rb=(struct rollback_table){.magic={'O','U','R','O','S','R','B','1'}};
    if (exists_out) { *exists_out=false; }
    uint32_t size;enum fs_result result=vfs_file_size(rollback_path,&size);
    if (result==FS_NOT_FOUND) { return FS_OK; }
    if (result!=FS_OK) { return result; }
    if (size!=sizeof(*rb)) { return FS_CORRUPT; }
    size_t bytes=0;
    result=vfs_read(rollback_path,0,rb,sizeof(*rb),&bytes);
    if (result!=FS_OK) { return result; }
    if (bytes!=sizeof(*rb) || !crypto_equal(rb->magic,"OUROSRB1",8)) { return FS_CORRUPT; }
    for (unsigned i=0;i<ACTIVE;++i) {
        const struct release *r=&rb->prev[i];
        if (r->slot && (r->slot>2 || !valid_release(r))) { return FS_CORRUPT; }
    }
    if (exists_out) { *exists_out=true; }
    return FS_OK;
}
static enum fs_result save_rollback(const struct rollback_table *rb)
{
    enum fs_result result=vfs_write(next_rollback,rb,sizeof(*rb));
    if (result!=FS_OK) { return result; }
    set_private_mode(next_rollback,0600);
    result=vfs_data_sync();
    if (result!=FS_OK) { return result; }
    result=vfs_publish("/",next_rollback,rollback_path);
    return result==FS_OK ? vfs_data_sync() : result;
}
static void application_dir(char out[RAMFS_PATH_MAX],const char *name,unsigned slot)
{
    char *end=append(out,root);*end++='/';end=append(end,name);
    *end++='-';*end++=(char)('0'+slot);*end=0;
}
static void member_path(char out[RAMFS_PATH_MAX],const struct release *r,const char *name)
{
    application_dir(out,r->id.name,r->slot);
    char *end=out+length(out);*end++='/';append(end,name);
}
enum fs_result package_path(const char *name,char out[RAMFS_PATH_MAX])
{
    if (!label(name,NAMES,false)) { return FS_INVALID_PATH; }
    struct registry state;enum fs_result result=load_registry(&state);
    if (result!=FS_OK) { return result; }
    int index=find(&state,name);
    if (index<0) { return FS_NOT_FOUND; }
    application_dir(out,name,state.apps[index].slot);
    return FS_OK;
}
static enum fs_result verify_member(const char *path,const struct member *member)
{
    uint32_t size;enum fs_result result=vfs_file_size(path,&size);
    if (result!=FS_OK) { return result; }
    if (size!=member->bytes) { return FS_CORRUPT; }
    struct sha256 sum;sha256_init(&sum);
    unsigned char buffer[512],hash[32];
    for (uint32_t offset=0;offset<size;) {
        size_t bytes,want=size-offset;
        if (want>sizeof(buffer)) { want=sizeof(buffer); }
        result=vfs_read(path,offset,buffer,want,&bytes);
        if (result!=FS_OK) { return result; }
        if (bytes!=want) { return FS_IO; }
        sha256_update(&sum,buffer,bytes);offset+=(uint32_t)bytes;
    }
    sha256_final(&sum,hash);
    return crypto_equal(hash,member->digest,32) ? FS_OK : FS_CORRUPT;
}

void package_desktop_entries(struct proc_output *out)
{
    struct registry state;
    if (load_registry(&state)!=FS_OK) { return; }
    for (unsigned i=0;i<ACTIVE;++i) {
        const struct release *r=&state.apps[i];
        if (!r->slot) { continue; }
        const struct member *main=NULL,*association=NULL;
        for (unsigned j=0;j<r->file_count;++j) {
            if (same(r->files[j].name,"main.elf")) { main=&r->files[j]; }
            if (same(r->files[j].name,"desktop.txt")) { association=&r->files[j]; }
        }
        if (!main) { continue; }
        char path[RAMFS_PATH_MAX],ext[16]={0};
        if (association) {
            member_path(path,r,association->name);
            size_t bytes=0;
            if (association->bytes>=sizeof(ext) || verify_member(path,association)!=FS_OK ||
                vfs_read(path,0,ext,sizeof(ext)-1,&bytes)!=FS_OK || bytes!=association->bytes ||
                bytes<2 || ext[0]!='.') { continue; }
            bool valid=true;
            for (size_t j=1;j<bytes;++j) {
                char c=ext[j];valid&=(c>='a' && c<='z') || (c>='0' && c<='9');
            }
            if (!valid) { continue; }
        }
        member_path(path,r,main->name);
        proc_text(out,r->id.name);proc_text(out," ");proc_text(out,path);proc_text(out," ");
        proc_text(out,ext[0] ? ext : "-");proc_text(out,"\n");
    }
}
static enum fs_result verify_release(const struct release *r)
{
    for (unsigned i=0;i<r->file_count;++i) {
        char path[RAMFS_PATH_MAX];member_path(path,r,r->files[i].name);
        enum fs_result result=verify_member(path,&r->files[i]);
        if (result!=FS_OK) { return result; }
    }
    return FS_OK;
}
static void kernel_abi_info(struct sdk_abi_info *out)
{
    out->sdk_version=OUROS_SDK_VERSION;
    out->syscall_abi=OUROS_SYSCALL_ABI_VERSION;
    out->arch=package_host_arch();
    sdk_caps_copy(out->features,sizeof(out->features),
                  "native,posix,packages,services,positioned_io,file_locks,shared_libc,tls13,gui,canvas");
    if (vfs_data_v7()) {
        size_t n=length(out->features);
        if (n+4<sizeof(out->features)) { append(out->features+n,",v7"); }
    }
}
static enum fs_result check_compat_bytes(const struct identity *id,const unsigned char *data,size_t bytes)
{
    struct sdk_abi_info host;
    char reason[SDK_REASON_MAX];
    kernel_abi_info(&host);
    if (sdk_compat_check((const char *)data,bytes,&host,reason)) { return FS_OK; }
    console_write("Package incompatible ");console_write(id->name);console_write(" ");
    console_write(id->version);console_write(": ");console_write(reason);console_write("\n");
    return FS_UNSUPPORTED;
}
static enum fs_result check_bundle_compat(const struct bundle *b)
{
    for (unsigned i=0;i<b->release.file_count;++i) {
        if (same(b->release.files[i].name,"compat.txt")) {
            return check_compat_bytes(&b->release.id,b->payload[i],b->release.files[i].bytes);
        }
    }
    return FS_OK;
}
static enum fs_result check_release_compat(const struct release *r)
{
    for (unsigned i=0;i<r->file_count;++i) {
        if (!same(r->files[i].name,"compat.txt")) { continue; }
        char path[RAMFS_PATH_MAX];member_path(path,r,r->files[i].name);
        enum fs_result result=verify_member(path,&r->files[i]);
        if (result!=FS_OK) { return result; }
        if (r->files[i].bytes>SDK_COMPAT_MAX) {
            console_write("Package incompatible ");console_write(r->id.name);console_write(" ");
            console_write(r->id.version);console_write(": invalid compat.txt\n");
            return FS_UNSUPPORTED;
        }
        unsigned char buf[SDK_COMPAT_MAX];
        size_t got=0;
        result=vfs_read(path,0,buf,r->files[i].bytes,&got);
        if (result!=FS_OK) { return result; }
        if (got!=r->files[i].bytes) { return FS_IO; }
        return check_compat_bytes(&r->id,buf,got);
    }
    return FS_OK;
}
static bool ends_with(const char *s,const char *suffix)
{
    size_t sl=length(s),xl=length(suffix);
    return sl>=xl && same(s+sl-xl,suffix);
}
static bool is_config_member(const char *name)
{
    return same(name,"config.txt") || ends_with(name,".cfg") || ends_with(name,".conf");
}
static void print_short_hash(const unsigned char digest[32])
{
    static const char hex[]="0123456789abcdef";
    for (unsigned i=0;i<8;++i) {
        console_putc(hex[digest[i]>>4]);console_putc(hex[digest[i]&15]);
    }
}
static void print_signed_delta(int64_t delta)
{
    if (delta>0) { console_putc('+');console_u64((uint64_t)delta); }
    else if (delta<0) { console_putc('-');console_u64((uint64_t)(-(delta+1))+1); }
    else { console_putc('0'); }
}
static uint64_t release_total_bytes(const struct release *r)
{
    uint64_t total=0;
    for (unsigned i=0;i<r->file_count;++i) { total+=r->files[i].bytes; }
    return total;
}
static const struct member *find_member(const struct release *r,const char *name)
{
    if (!r) { return NULL; }
    for (unsigned i=0;i<r->file_count;++i) {
        if (same(r->files[i].name,name)) { return &r->files[i]; }
    }
    return NULL;
}
static bool text_has_nul(const unsigned char *data,size_t bytes)
{
    for (size_t i=0;i<bytes;++i) { if (!data[i]) { return true; } }
    return false;
}
static void print_diff_line(char prefix,const unsigned char *line,size_t len)
{
    console_putc(prefix);console_putc(' ');
    for (size_t i=0;i<len && i<72;++i) {
        unsigned char c=line[i];
        console_putc((c>=32 && c<127) ? (char)c : '?');
    }
    console_write("\n");
}
static void print_config_diff(const unsigned char *old_data,size_t old_len,
                              const unsigned char *new_data,size_t new_len)
{
    if (old_len>4096 || new_len>4096 || text_has_nul(old_data,old_len) || text_has_nul(new_data,new_len)) {
        console_write("  (diff omitted: binary or >4096 bytes)\n");return;
    }
    size_t oa=0,na=0;unsigned emitted=0;
    while (oa<old_len || na<new_len) {
        size_t oe=oa,ne=na;
        while (oe<old_len && old_data[oe]!='\n') { ++oe; }
        while (ne<new_len && new_data[ne]!='\n') { ++ne; }
        size_t ol=oe-oa,nl=ne-na;
        if (ol && old_data[oa+ol-1]=='\r') { --ol; }
        if (nl && new_data[na+nl-1]=='\r') { --nl; }
        bool equal=oa<old_len && na<new_len && ol==nl &&
            (!ol || crypto_equal(old_data+oa,new_data+na,ol));
        if (!equal) {
            if (emitted>=24) { console_write("  ... (diff truncated)\n");return; }
            if (oa<old_len) { print_diff_line('-',old_data+oa,ol);++emitted; }
            if (na<new_len && emitted<24) { print_diff_line('+',new_data+na,nl);++emitted; }
        }
        oa=oe<old_len ? oe+1 : old_len;
        na=ne<new_len ? ne+1 : new_len;
    }
}
static void preview_config_changes(const struct release *old_r,const struct bundle *new_b)
{
    const struct release *new_r=&new_b->release;
    for (unsigned i=0;i<new_r->file_count;++i) {
        const struct member *nm=&new_r->files[i];
        if (!is_config_member(nm->name)) { continue; }
        const struct member *om=find_member(old_r,nm->name);
        if (!om) {
            console_write("config ");console_write(new_r->id.name);console_write(" ");
            console_write(nm->name);console_write(": added (0B -> ");
            console_u64(nm->bytes);console_write("B)\n");
        } else if (om->bytes==nm->bytes && crypto_equal(om->digest,nm->digest,32)) {
            console_write("config ");console_write(new_r->id.name);console_write(" ");
            console_write(nm->name);console_write(": unchanged (");
            console_u64(nm->bytes);console_write("B)\n");
        } else {
            console_write("config ");console_write(new_r->id.name);console_write(" ");
            console_write(nm->name);console_write(": modified (");
            console_u64(om->bytes);console_write("B -> ");console_u64(nm->bytes);
            console_write("B, ");print_short_hash(om->digest);console_write(" -> ");
            print_short_hash(nm->digest);console_write(")\n");
            if (om->bytes<=4096 && nm->bytes<=4096) {
                char path[RAMFS_PATH_MAX];member_path(path,old_r,om->name);
                unsigned char *old_buf=om->bytes ? kmalloc(om->bytes) : NULL;
                if (!om->bytes || old_buf) {
                    size_t got=0;
                    enum fs_result r=om->bytes ? vfs_read(path,0,old_buf,om->bytes,&got) : FS_OK;
                    if (r==FS_OK && got==om->bytes) {
                        print_config_diff(old_buf,got,new_b->payload[i],nm->bytes);
                    }
                    if (old_buf) { (void)kfree(old_buf); }
                }
            } else {
                console_write("  (diff omitted: >4096 bytes)\n");
            }
        }
    }
    if (!old_r) { return; }
    for (unsigned i=0;i<old_r->file_count;++i) {
        const struct member *om=&old_r->files[i];
        if (!is_config_member(om->name) || find_member(new_r,om->name)) { continue; }
        console_write("config ");console_write(new_r->id.name);console_write(" ");
        console_write(om->name);console_write(": removed (");
        console_u64(om->bytes);console_write("B -> 0B)\n");
    }
}
static void compute_plan_hashes(const struct plan *plan,const struct registry *old,
                                const struct registry *next,const struct catalog *repo,
                                unsigned char index_hash[32],unsigned char plan_id[32])
{
    digest(old,sizeof(*old),index_hash);
    struct sha256 sum;
    sha256_init(&sum);
    sha256_update(&sum,index_hash,32);
    sha256_update(&sum,repo->origin.catalog,32);
    unsigned char count=(unsigned char)plan->ordered;
    sha256_update(&sum,&count,1);
    for (unsigned i=0;i<plan->ordered;++i) {
        const struct selection *s=&plan->selected[plan->order[i]];
        unsigned char kind=(unsigned char)(s->bundle ? 'S' : 'R');
        sha256_update(&sum,&kind,1);
        sha256_update(&sum,&s->release->id,sizeof(s->release->id));
        int old_at=find(old,s->release->id.name);
        if (old_at>=0) { sha256_update(&sum,&old->apps[old_at].id,sizeof(old->apps[old_at].id)); }
        int next_at=find(next,s->release->id.name);
        if (next_at>=0) {
            const struct release *nr=&next->apps[next_at];
            sha256_update(&sum,&nr->slot,1);
            sha256_update(&sum,&nr->file_count,1);
            for (unsigned f=0;f<nr->file_count;++f) {
                sha256_update(&sum,nr->files[f].name,PATHS);
                sha256_update(&sum,&nr->files[f].bytes,4);
                sha256_update(&sum,nr->files[f].digest,32);
            }
        }
    }
    sha256_final(&sum,plan_id);
}

bool package_link_retain(unsigned pin)
{
    if (!pin || pin>sizeof(library_pins)/sizeof(library_pins[0]) ||
        !library_pins[pin-1].refs || library_pins[pin-1].refs==UINT32_MAX) { return false; }
    ++library_pins[pin-1].refs;return true;
}

void package_link_release(unsigned pin)
{
    if (pin && pin<=sizeof(library_pins)/sizeof(library_pins[0]) && library_pins[pin-1].refs) {
        --library_pins[pin-1].refs;
    }
}

static unsigned library_pin(const char *directory)
{
    unsigned empty=0;
    for (unsigned i=0;i<sizeof(library_pins)/sizeof(library_pins[0]);++i) {
        if (!library_pins[i].refs) { if (!empty) { empty=i+1; } }
        else if (same(directory,library_pins[i].directory)) {
            return package_link_retain(i+1) ? i+1 : 0;
        }
    }
    if (empty) {
        append(library_pins[empty-1].directory,directory);
        library_pins[empty-1].refs=1;
    }
    return empty;
}

static unsigned dependency_set(const struct registry *state,unsigned index)
{
    unsigned pending=1u<<index,visited=0;
    while (pending) {
        unsigned next=(unsigned)__builtin_ctz(pending);
        pending&=~(1u<<next);visited|=1u<<next;
        const struct release *r=&state->apps[next];
        for (unsigned j=0;j<r->dep_count;++j) {
            int dep=find(state,r->deps[j].name);
            if (dep>=0 && !(visited&(1u<<(unsigned)dep))) { pending|=1u<<(unsigned)dep; }
        }
    }
    return visited;
}

enum fs_result package_library(const char *program,const char *name,char path[RAMFS_PATH_MAX],unsigned *pin)
{
    for (unsigned i=0;i<sizeof(root)-1;++i) { if (program[i]!=root[i]) { return FS_NOT_FOUND; } }
    if (program[sizeof(root)-1]!='/') { return FS_NOT_FOUND; }
    struct registry state;
    enum fs_result result=load_registry(&state);
    if (result!=FS_OK) { return result; }
    unsigned selected=0;
    for (unsigned i=0;i<ACTIVE;++i) {
        char main[RAMFS_PATH_MAX];
        if (!state.apps[i].slot) { continue; }
        member_path(main,&state.apps[i],"main.elf");
        if (same(main,program)) { selected=dependency_set(&state,i);break; }
    }
    if (!selected) { return FS_ACCESS; }
    char normalized[PATHS];
    size_t n=length(name);
    if (n>=sizeof(normalized)) { return FS_NOT_FOUND; }
    for (size_t i=0;i<=n;++i) {
        char c=name[i];normalized[i]=c>='A' && c<='Z' ? (char)(c-'A'+'a') : c;
    }
    const struct release *provider=NULL;
    const struct member *member=NULL;
    for (unsigned i=0;i<ACTIVE;++i) {
        const struct release *r=&state.apps[i];
        if (!(selected&(1u<<i))) { continue; }
        for (unsigned j=0;j<r->file_count;++j) {
            if (!same(r->files[j].name,normalized)) { continue; }
            if (provider) { return FS_BUSY; }
            provider=r;member=&r->files[j];
        }
    }
    if (!provider) { return FS_NOT_FOUND; }
    member_path(path,provider,member->name);
    result=verify_member(path,member);
    if (result!=FS_OK) { return result; }
    char directory[RAMFS_PATH_MAX];application_dir(directory,provider->id.name,provider->slot);
    *pin=library_pin(directory);
    return *pin ? FS_OK : FS_NO_NODES;
}

static bool slot_busy(const char *path)
{
    if (process_service_uses_path(path)) { return true; }
    for (unsigned i=0;i<sizeof(library_pins)/sizeof(library_pins[0]);++i) {
        if (library_pins[i].refs && same(path,library_pins[i].directory)) { return true; }
    }
    return false;
}
static enum fs_result select_release(const struct catalog *repo,const struct registry *state,
    const struct identity *id,struct plan *plan)
{
    for (unsigned i=0;i<plan->count;++i) {
        const struct selection *s=&plan->selected[i];
        if (same(s->release->id.name,id->name)) {
            return s->ready && same_id(&s->release->id,id) ? FS_OK : FS_BUSY;
        }
    }
    if (plan->count==ACTIVE) { return FS_NO_NODES; }
    unsigned position=plan->count;
    struct selection *s=&plan->selected[position];
    int old=find(state,id->name);
    if (old>=0 && same_id(&state->apps[old].id,id)) { s->release=&state->apps[old]; }
    else {
        unsigned host=package_host_arch();
        const struct bundle *any=NULL;bool foreign=false;
        for (unsigned i=0;i<repo->count;++i) {
            const struct bundle *b=&repo->bundles[i];
            if (!same_id(&b->release.id,id)) { continue; }
            if (b->arch==host) { s->bundle=b;s->release=&b->release;break; }
            if (b->arch==PACKAGE_ARCH_ANY) { if (!any) { any=b; } }
            else { foreign=true; }
        }
        if (!s->release && any) { s->bundle=any;s->release=&any->release; }
        if (!s->release) { return foreign ? FS_UNSUPPORTED : FS_NOT_FOUND; }
    }
    ++plan->count;
    for (unsigned i=0;i<s->release->dep_count;++i) {
        enum fs_result result=select_release(repo,state,&s->release->deps[i],plan);
        if (result!=FS_OK) { return result; }
    }
    s->ready=true;plan->order[plan->ordered++]=position;return FS_OK;
}
struct directory_files { char names[FILES][PATHS];uint64_t sizes[FILES];unsigned count;bool invalid; };
static void remember_file(const char *name,bool dir,size_t bytes,void *opaque)
{
    struct directory_files *contents=opaque;
    if (dir || contents->count==FILES || !filename(name)) { contents->invalid=true;return; }
    contents->sizes[contents->count]=(uint64_t)bytes;
    append(contents->names[contents->count++],name);
}
static enum fs_result clear_slot_bytes(const char *name,unsigned slot,uint64_t *reclaimed)
{
    char path[RAMFS_PATH_MAX];application_dir(path,name,slot);
    if (slot_busy(path)) { return FS_BUSY; }
    struct directory_files contents={0};
    enum fs_result result=vfs_list(path,remember_file,&contents);
    if (result==FS_NOT_FOUND) { return FS_OK; }
    if (result!=FS_OK) { return result; }
    if (contents.invalid) { return FS_CORRUPT; }
    char *end=path+length(path);*end='/';
    uint64_t bytes=0;
    for (unsigned i=0;i<contents.count;++i) {
        append(end+1,contents.names[i]);
        uint32_t actual=0;
        uint64_t size=vfs_file_size(path,&actual)==FS_OK ? (uint64_t)actual : contents.sizes[i];
        result=vfs_remove(path,false);
        if (result!=FS_OK) { return result; }
        bytes+=size;
    }
    *end=0;
    result=vfs_remove(path,true);
    if (result==FS_OK && reclaimed) { *reclaimed+=bytes; }
    return result;
}
static enum fs_result clear_slot(const char *name,unsigned slot)
{ return clear_slot_bytes(name,slot,NULL); }

static bool parse_slot_dir(const char *name,char pkg_out[NAMES],unsigned *slot_out)
{
    size_t n=length(name);
    if (n<3 || name[n-2]!='-' || (name[n-1]!='1' && name[n-1]!='2')) { return false; }
    size_t base=n-2;
    if (base>=NAMES) { return false; }
    copy(pkg_out,name,base);pkg_out[base]=0;
    if (!label(pkg_out,NAMES,false)) { return false; }
    *slot_out=(unsigned)(name[n-1]-'0');
    return true;
}
enum { PKG_SCAN_MAX=32 };
struct pkg_root_entry { char name[RAMFS_PATH_MAX];bool dir;uint64_t bytes; };
struct pkg_root_scan { struct pkg_root_entry entries[PKG_SCAN_MAX];unsigned count; };
static void remember_pkg_entry(const char *name,bool dir,size_t bytes,void *opaque)
{
    struct pkg_root_scan *scan=opaque;
    if (scan->count==PKG_SCAN_MAX || length(name)>=RAMFS_PATH_MAX) { return; }
    struct pkg_root_entry *e=&scan->entries[scan->count++];
    append(e->name,name);e->dir=dir;e->bytes=(uint64_t)bytes;
}
static enum fs_result cleanup_unused(uint64_t *reclaimed_out,unsigned *kept_rollback_out,unsigned *kept_busy_out)
{
    uint64_t reclaimed=0;unsigned kept_rollback=0,kept_busy=0;
    struct registry state;
    enum fs_result r=load_registry(&state);
    if (r!=FS_OK) { return r; }
    struct rollback_table rb;bool rb_exists=false;
    enum fs_result rb_res=load_rollback(&rb,&rb_exists);
    bool rb_corrupt=rb_res!=FS_OK;
    struct pkg_root_scan *scan=kmalloc(sizeof(*scan));
    if (!scan) { return FS_NO_MEMORY; }
    scan->count=0;
    r=vfs_list(root,remember_pkg_entry,scan);
    if (r==FS_NOT_FOUND) { (void)kfree(scan);r=FS_OK;goto done; }
    if (r!=FS_OK) { (void)kfree(scan);return r; }
    bool dirty=false;
    for (unsigned i=0;i<scan->count;++i) {
        const struct pkg_root_entry *e=&scan->entries[i];
        char full[RAMFS_PATH_MAX];
        if (length(root)+1+length(e->name)>=sizeof(full)) { continue; }
        char *end=append(full,root);*end++='/';append(end,e->name);
        if (!e->dir) {
            if (ends_with(e->name,".next")) {
                uint32_t actual=0;
                uint64_t size=vfs_file_size(full,&actual)==FS_OK ? (uint64_t)actual : e->bytes;
                if (vfs_remove(full,false)==FS_OK) { reclaimed+=size;dirty=true; }
            }
            continue;
        }
        char pkg[NAMES];unsigned slot=0;
        if (!parse_slot_dir(e->name,pkg,&slot)) { continue; }
        if (slot_busy(full)) { ++kept_busy;continue; }
        int at=find(&state,pkg);
        if (at>=0 && state.apps[at].slot==slot) { continue; }
        if (at>=0 && (rb_corrupt || (rb_exists && rb.prev[at].slot==slot &&
            same(rb.prev[at].id.name,pkg) && verify_release(&rb.prev[at])==FS_OK))) {
            ++kept_rollback;continue;
        }
        uint64_t removed=0;
        if (clear_slot_bytes(pkg,slot,&removed)==FS_OK) { reclaimed+=removed;dirty=true; }
    }
    (void)kfree(scan);
    if (dirty) { r=vfs_data_sync(); }
done:
    if (reclaimed_out) { *reclaimed_out=reclaimed; }
    if (kept_rollback_out) { *kept_rollback_out=kept_rollback; }
    if (kept_busy_out) { *kept_busy_out=kept_busy; }
    return r;
}
static enum fs_result prune_package(const char *name,uint64_t *reclaimed_out)
{
    struct registry state;
    enum fs_result r=load_registry(&state);
    if (r!=FS_OK) { return r; }
    int at=find(&state,name);
    if (at<0) { return FS_NOT_FOUND; }
    unsigned inactive=state.apps[at].slot==1 ? 2 : 1;
    uint64_t reclaimed=0;
    r=clear_slot_bytes(name,inactive,&reclaimed);
    if (r!=FS_OK) { return r; }
    struct rollback_table rb;bool rb_exists=false;
    if (load_rollback(&rb,&rb_exists)==FS_OK && rb_exists && rb.prev[at].slot==inactive) {
        rb.prev[at]=(struct release){0};
        rb.origins[at]=(struct provenance){0};
        r=save_rollback(&rb);
        if (r!=FS_OK) { return r; }
    } else {
        r=vfs_data_sync();
        if (r!=FS_OK) { return r; }
    }
    if (reclaimed_out) { *reclaimed_out=reclaimed; }
    return FS_OK;
}
static enum fs_result rollback_package(const char *name,char version_out[VERSIONS])
{
    struct registry state;
    enum fs_result r=load_registry(&state);
    if (r!=FS_OK) { return r; }
    int at=find(&state,name);
    if (at<0) { return FS_NOT_FOUND; }
    struct rollback_table rb;bool rb_exists=false;
    r=load_rollback(&rb,&rb_exists);
    if (r!=FS_OK) { return r; }
    if (!rb_exists || !rb.prev[at].slot || rb.prev[at].slot==state.apps[at].slot ||
        !same(rb.prev[at].id.name,name)) { return FS_NOT_FOUND; }
    r=verify_release(&rb.prev[at]);
    if (r!=FS_OK) { return r; }
    r=check_release_compat(&rb.prev[at]);
    if (r!=FS_OK) { return r; }
    struct registry candidate=state;
    candidate.apps[at]=rb.prev[at];
    candidate.origins[at]=rb.origins[at];
    if (!dependencies(&candidate)) { return FS_BUSY; }
    struct release previous=state.apps[at];
    struct provenance previous_origin=state.origins[at];
    rb.prev[at]=previous;
    rb.origins[at]=previous_origin;
    r=vfs_write(next_index,&candidate,sizeof(candidate));
    if (r!=FS_OK) { return r; }
    set_private_mode(next_index,0600);
    r=vfs_data_sync();
    if (r!=FS_OK) { return r; }
    r=vfs_publish("/",next_index,index_path);
    if (r!=FS_OK) { return r; }
    r=vfs_data_sync();
    if (r!=FS_OK) { return r; }
    r=save_rollback(&rb);
    if (r==FS_OK && version_out) { append(version_out,candidate.apps[at].id.version); }
    return r;
}
static enum fs_result stage(const struct release *r,const struct bundle *bundle)
{
    enum fs_result result=clear_slot(r->id.name,r->slot);
    if (result!=FS_OK) { return result; }
    char path[RAMFS_PATH_MAX];application_dir(path,r->id.name,r->slot);
    result=vfs_mkdir(path);
    if (result!=FS_OK) { return result; }
    set_private_mode(path,0700);
    for (unsigned i=0;i<r->file_count;++i) {
        member_path(path,r,r->files[i].name);
        result=vfs_write(path,bundle->payload[i],r->files[i].bytes);
        if (result!=FS_OK) { return result; }
        set_private_mode(path,same(r->files[i].name,"main.elf") ? 0700 : 0600);
    }
    return verify_release(r);
}
static enum fs_result plan_catalog(const struct catalog *repo,const struct identity *requested,
                                   struct plan *plan,struct registry *old,struct registry *next)
{
    enum fs_result result=load_registry(old);
    if (result!=FS_OK) { return result; }
    result=select_release(repo,old,requested,plan);
    if (result!=FS_OK) { return result; }
    *next=*old;
    for (unsigned i=0;i<plan->count;++i) {
        const struct selection *s=&plan->selected[i];
        if (!s->bundle) {
            result=verify_release(s->release);
            if (result!=FS_OK) { return result; }
            continue;
        }
        int at=find(old,s->release->id.name);
        if (at<0) {
            for (at=0;at<ACTIVE && next->apps[at].slot;++at) {}
            if (at==ACTIVE) { return FS_NO_NODES; }
        }
        next->apps[at]=*s->release;
        next->apps[at].slot=old->apps[at].slot==1 ? 2 : 1;
        next->origins[at]=repo->origin;
    }
    return dependencies(next) ? FS_OK : FS_BUSY;
}
static enum fs_result install_plan(const struct plan *plan,const struct registry *next,const struct registry *old)
{
    enum fs_result result=FS_OK;
    bool changed=false;
    for (unsigned i=0;i<plan->count;++i) { changed|=plan->selected[i].bundle!=NULL; }
    if (!changed) { return FS_OK; }
    size_t limit=vfs_write_limit("/data/.pkg");
    for (unsigned i=0;i<plan->count;++i) {
        const struct selection *s=&plan->selected[i];
        if (!s->bundle) { continue; }
        const struct release *release=&next->apps[find(next,s->release->id.name)];
        for (unsigned f=0;f<release->file_count;++f) {
            if (release->files[f].bytes>limit) { return FS_FILE_TOO_LARGE; }
        }
        char directory[RAMFS_PATH_MAX];
        application_dir(directory,release->id.name,release->slot);
        if (slot_busy(directory)) { return FS_BUSY; }
    }
    result=vfs_mkdir(root);
    if (result!=FS_OK && result!=FS_EXISTS) { return result; }
    set_private_mode(root,0700);
    for (unsigned i=0;i<plan->ordered;++i) {
        const struct selection *s=&plan->selected[plan->order[i]];
        if (!s->bundle) { continue; }
        result=stage(&next->apps[find(next,s->release->id.name)],s->bundle);
        if (result!=FS_OK) { return result; }
    }
    struct rollback_table rb;bool rb_exists=false,rb_changed=false;
    if (load_rollback(&rb,&rb_exists)!=FS_OK) {
        rb=(struct rollback_table){.magic={'O','U','R','O','S','R','B','1'}};
        rb_exists=false;
    }
    for (unsigned i=0;i<ACTIVE;++i) {
        if (next->apps[i].slot && old->apps[i].slot &&
            same(old->apps[i].id.name,next->apps[i].id.name) &&
            old->apps[i].slot!=next->apps[i].slot) {
            rb.prev[i]=old->apps[i];
            rb.origins[i]=old->origins[i];
            rb_changed=true;
        } else if (rb.prev[i].slot && (!next->apps[i].slot ||
                   !same(rb.prev[i].id.name,next->apps[i].id.name))) {
            rb.prev[i]=(struct release){0};
            rb.origins[i]=(struct provenance){0};
            rb_changed=true;
        }
    }
    /* The active index remains authoritative until the atomic rename. */
    result=vfs_data_sync();
    if (result!=FS_OK) { return result; }
    if (package_checkpoint(1)) { return FS_AGAIN; }
    result=vfs_write(next_index,next,sizeof(*next));
    if (result!=FS_OK) { return result; }
    set_private_mode(next_index,0600);
    result=vfs_data_sync();
    if (result!=FS_OK) { return result; }
    if (package_checkpoint(2)) { return FS_AGAIN; }
    result=vfs_publish("/",next_index,index_path);
    if (result!=FS_OK) { return result; }
    result=vfs_data_sync();
    if (result==FS_OK && rb_changed) { result=save_rollback(&rb); }
    if (result==FS_OK && package_checkpoint(3)) { return FS_AGAIN; }
    if (result==FS_OK) {
        uint64_t reclaimed=0;
        if (cleanup_unused(&reclaimed,NULL,NULL)==FS_OK && reclaimed) {
            console_write("Reclaimed ");console_u64(reclaimed);
            console_write(" bytes from inactive package payloads.\n");
        }
    }
    return result;
}
enum catalog_action { CATALOG_LIST,CATALOG_REFRESH,CATALOG_PLAN,CATALOG_IMPORT,CATALOG_INSTALL };
struct package_query { unsigned index;struct uos_pkg_report *out;const unsigned char *expected; };
static void report_row(struct uos_pkg_row *row,const struct identity *id,bool stage)
{ append(row->name,id->name);append(row->version,id->version);row->stage=stage; }

static enum fs_result open_catalog_and_run(const char *source,const char *index,const struct identity *requested,
                                          enum catalog_action action,const struct block_device *rescue_disk,struct package_query *query)
{
    enum fs_result result=ensure_trust_loaded();
    if (result!=FS_OK) { return result; }
    if (!anchor_count) { return FS_ACCESS; }
    uint32_t bytes=0;
    vfs_package_edit(true);
    result=vfs_file_size(source,&bytes);
    vfs_package_edit(false);
    if (result!=FS_OK) { return result; }
    if (bytes<18 || bytes>MAX_REPOSITORY) { return FS_FILE_TOO_LARGE; }
    uint64_t physical;unsigned pages=(bytes+4095)/4096;
    if (!page_alloc_run(pages,&physical)) { return FS_NO_MEMORY; }
    if (!mmu_dma_buffer(physical,(size_t)pages*4096)) { result=FS_NO_MEMORY;goto release; }
    unsigned char *raw=(void *)(uintptr_t)physical;
    size_t read=0;
    vfs_package_edit(true);
    result=vfs_read(source,0,raw,bytes,&read);
    vfs_package_edit(false);
    if (result==FS_OK) {
        struct catalog *repo=kmalloc(sizeof(*repo));
        unsigned char *decoded=NULL;
        size_t catalog_bytes=bytes;
        const unsigned char *catalog=raw;
        if (!repo) { result=FS_NO_MEMORY; }
        else {
            unsigned char *rp=(void *)repo;
            for (size_t z=0;z<sizeof(*repo);++z) { rp[z]=0; }
        }
        if (result==FS_OK && read!=bytes) { result=FS_IO; }
        struct fresh_record new_fresh={0};
        if (result==FS_OK && index) { result=verify_index(index,raw,bytes,&new_fresh); }
        if (result==FS_OK && !index && same(source,catalog_path)) {
            struct fresh_record current;
            result=read_fresh(&current);
            if (result==FS_OK && current.sequence) {
                unsigned char hash[32];digest(raw,bytes,hash);
                if (!crypto_equal(hash,current.catalog,32)) { result=FS_ACCESS; }
                if (action==CATALOG_PLAN || action==CATALOG_INSTALL) {
                    struct utc_sample now;
                    if (system_utc(&now)!=UTC_OK || now.seconds>=current.expires) { result=FS_ACCESS; }
                }
            }
        }
        if (result==FS_OK && raw[0]==0x1f && raw[1]==0x8b) {
            decoded=kmalloc(MAX_REPOSITORY);
            if (!decoded) { result=FS_NO_MEMORY; }
            else if (!gzip_unpack(raw,bytes,decoded,MAX_REPOSITORY,&catalog_bytes)) { result=FS_CORRUPT; }
            else { catalog=decoded; }
        }
        if (result==FS_OK && !verified_catalog(catalog,catalog_bytes,repo)) { result=FS_CORRUPT; }
        struct registry old,next;
        struct plan plan={0};
        if (result==FS_OK && (action==CATALOG_IMPORT || rescue_disk)) {
            /* An offline bundle must be complete even on a fresh system. */
            old=(struct registry){0};
            result=select_release(repo,&old,requested,&plan);
            plan=(struct plan){0};
        }
        if (result==FS_OK && requested) {
            vfs_package_edit(true);
            result=plan_catalog(repo,requested,&plan,&old,&next);
            vfs_package_edit(false);
        }
        if (result==FS_OK && requested && (action==CATALOG_PLAN || action==CATALOG_INSTALL)) {
            for (unsigned i=0;i<plan.ordered && result==FS_OK;++i) {
                const struct selection *node=&plan.selected[plan.order[i]];
                if (node->bundle) { result=check_bundle_compat(node->bundle); }
            }
        }
        if (result==FS_OK && new_fresh.sequence &&
            (action==CATALOG_REFRESH || action==CATALOG_IMPORT || action==CATALOG_INSTALL)) {
            result=save_fresh(&new_fresh);
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
            if (result==FS_OK && freshness_cut) {
                console_write("Freshness cut after durable metadata.\n");result=FS_IO;
            }
#endif
        }
        if (result==FS_OK) {
            if (query && action==CATALOG_LIST) {
                unsigned seen=0,host=package_host_arch();
                result=FS_NOT_FOUND;
                for (unsigned i=0;i<repo->count;++i) {
                    const struct bundle *b=&repo->bundles[i];
                    if (b->arch!=host && b->arch!=PACKAGE_ARCH_ANY) { continue; }
                    bool seen_id=false;
                    for (unsigned j=0;j<i;++j) {
                        const struct bundle *prior=&repo->bundles[j];
                        if ((prior->arch==host || prior->arch==PACKAGE_ARCH_ANY) &&
                            same_id(&prior->release.id,&b->release.id)) { seen_id=true;break; }
                    }
                    if (seen_id || seen++<query->index) { continue; }
                    report_row(&query->out->rows[query->out->count++],&b->release.id,false);
                    copy(query->out->signer,repo->origin.signer,32);
                    copy(query->out->catalog,repo->origin.catalog,32);
                    result=FS_OK;
                    if (query->out->count==UOS_PKG_PLAN_ROWS) { break; }
                }
            } else if (query && action==CATALOG_PLAN) {
                unsigned char index_hash[32];
                compute_plan_hashes(&plan,&old,&next,repo,index_hash,query->out->plan);
                copy(query->out->signer,repo->origin.signer,32);
                copy(query->out->catalog,repo->origin.catalog,32);
                query->out->count=plan.ordered;
                for (unsigned i=0;i<plan.ordered;++i) {
                    const struct selection *node=&plan.selected[plan.order[i]];
                    report_row(&query->out->rows[i],&node->release->id,node->bundle!=NULL);
                    if (node->bundle) { query->out->stage_bytes+=release_total_bytes(node->release); }
                }
            } else if (action==CATALOG_LIST) {
                for (unsigned i=0;i<repo->count;++i) {
                    const struct bundle *b=&repo->bundles[i];
                    const char *arch=package_arch_name(b->arch);
                    console_write(b->release.id.name);console_write(" ");
                    console_write(b->release.id.version);console_write(" ");
                    console_write(arch ? arch : "unknown");console_write("\n");
                }
            } else if (action==CATALOG_PLAN) {
                unsigned char index_hash[32],plan_id[32];
                compute_plan_hashes(&plan,&old,&next,repo,index_hash,plan_id);
                console_write("plan_id=");print_short_hash(plan_id);console_write("\n");
                uint64_t total_stage=0;int64_t total_delta=0;
                vfs_package_edit(true);
                for (unsigned i=0;i<plan.ordered;++i) {
                    const struct selection *node=&plan.selected[plan.order[i]];
                    console_write(node->bundle ? "stage " : "retain ");
                    console_write(node->release->id.name);console_write(" ");
                    console_write(node->release->id.version);console_write("\n");
                    if (node->bundle) {
                        int old_at=find(&old,node->release->id.name);
                        const struct release *old_r=old_at>=0 ? &old.apps[old_at] : NULL;
                        int next_at=find(&next,node->release->id.name);
                        uint64_t nb=release_total_bytes(node->release);
                        uint64_t ob=old_r ? release_total_bytes(old_r) : 0;
                        int64_t delta=(int64_t)nb-(int64_t)ob;
                        total_stage+=nb;total_delta+=delta;
                        console_write("detail ");console_write(node->release->id.name);
                        console_write(" was=");console_write(old_r ? old_r->id.version : "none");
                        console_write(" slot=");console_u64(next_at>=0 ? next.apps[next_at].slot : 0);
                        console_write(" bytes=");console_u64(nb);
                        console_write(" delta=");print_signed_delta(delta);console_write("\n");
                        preview_config_changes(old_r,node->bundle);
                    }
                }
                vfs_package_edit(false);
                console_write("space stage_bytes=");console_u64(total_stage);
                console_write(" delta_bytes=");print_signed_delta(total_delta);console_write("\n");
                last_plan.valid=true;
                last_plan.target=*requested;
                copy(last_plan.plan_id,plan_id,32);
                copy(last_plan.catalog_hash,repo->origin.catalog,32);
                copy(last_plan.index_hash,index_hash,32);
                console_write("Package plan verified.\n");
            } else if (action==CATALOG_REFRESH || action==CATALOG_IMPORT) {
                result=data_writable_volume(NULL);
                if (result==FS_OK) {
                    vfs_package_edit(true);
                    result=vfs_mkdir(root);
                    if (result==FS_OK || result==FS_EXISTS) {
                        set_private_mode(root,0700);
                        static const char pending[]="/data/.pkg/catalog.next";
                        result=vfs_write(pending,raw,bytes);
                        if (result==FS_OK) {
                            set_private_mode(pending,0600);
                            result=vfs_data_sync();
                        }
                        if (result==FS_OK) { result=vfs_publish("/",pending,catalog_path); }
                        if (result==FS_OK) { result=vfs_data_sync(); }
                    }
                    vfs_package_edit(false);
                }
                if (result==FS_OK) {
                    console_write(action==CATALOG_IMPORT ? "Offline bundle imported: " : "Repository catalog refreshed: ");
                    console_u64(repo->count);
                    console_write(" release(s).\n");
                }
            } else {
                unsigned char index_hash[32],plan_id[32];
                compute_plan_hashes(&plan,&old,&next,repo,index_hash,plan_id);
                if (last_plan.valid && same_id(&last_plan.target,requested)) {
                    if (crypto_equal(plan_id,last_plan.plan_id,32)) {
                        console_write("Plan matches preview ");print_short_hash(plan_id);console_write(".\n");
                    } else {
                        const char *why=!crypto_equal(index_hash,last_plan.index_hash,32) ? "installed packages changed" :
                            !crypto_equal(repo->origin.catalog,last_plan.catalog_hash,32) ? "catalog changed" :
                            "selection changed";
                        console_write("Plan recalculated: ");console_write(why);console_write(" (");
                        print_short_hash(last_plan.plan_id);console_write(" -> ");
                        print_short_hash(plan_id);console_write(").\n");
                    }
                }
                if (query && !crypto_equal(plan_id,query->expected,32)) { result=FS_AGAIN; }
                else { result=rescue_disk ? vfs_data_rescue_enable(rescue_disk) : data_writable_volume(NULL); }
                if (result==FS_OK) {
                    vfs_package_edit(true);
                    result=install_plan(&plan,&next,&old);
                    vfs_package_edit(false);
                    if (rescue_disk) { vfs_data_rescue_disable(); }
                    if (result==FS_OK) { last_plan.valid=false; }
                }
            }
        }
        if (decoded && !kfree(decoded)) { result=FS_IO; }
        if (repo && !kfree(repo)) { result=FS_IO; }
    }
    crypto_wipe(raw,bytes);
release:
    for (unsigned i=0;i<pages;++i) { if (!page_free(physical+(uint64_t)i*4096)) { result=FS_IO; } }
    return result;
}
static enum fs_result install(const char *source,const char *index,const struct identity *requested)
{ return open_catalog_and_run(source,index,requested,CATALOG_INSTALL,NULL,NULL); }

enum fs_result package_trust_info(unsigned char pins_out[4][32],unsigned *count_out,uint64_t *epoch_out)
{
    enum fs_result r=ensure_trust_loaded();
    if (r!=FS_OK) { return r; }
    if (pins_out) {
        for (unsigned i=0;i<TRUST_PINS;++i) { copy(pins_out[i],anchors[i],32); }
    }
    if (count_out) { *count_out=anchor_count; }
    if (epoch_out) { *epoch_out=trust_epoch; }
    return FS_OK;
}
enum fs_result package_trust_update(unsigned op,const unsigned char pin[32])
{
    enum fs_result r=ensure_trust_loaded();
    if (r!=FS_OK) { return r; }
    if (op==PACKAGE_TRUST_SAVE) { return save_trust_store(); }
    if ((op==PACKAGE_TRUST_SET || op==PACKAGE_TRUST_ADD || op==PACKAGE_TRUST_DROP) && !pin) {
        return FS_BAD_ARGUMENT;
    }
    unsigned char old_anchors[TRUST_PINS][32];
    copy(old_anchors,anchors,sizeof(anchors));
    unsigned old_count=anchor_count;
    if (op==PACKAGE_TRUST_CLEAR) {
        crypto_wipe(anchors,sizeof(anchors));anchor_count=0;
    } else if (op==PACKAGE_TRUST_SET) {
        crypto_wipe(anchors,sizeof(anchors));
        copy(anchors[0],pin,32);anchor_count=1;
    } else if (op==PACKAGE_TRUST_ADD) {
        if (anchor_index(pin)==anchor_count) {
            if (anchor_count==TRUST_PINS) { return FS_NO_NODES; }
            copy(anchors[anchor_count++],pin,32);
        }
    } else if (op==PACKAGE_TRUST_DROP) {
        unsigned at=anchor_index(pin);
        if (at==anchor_count) { return FS_NOT_FOUND; }
        --anchor_count;
        if (at!=anchor_count) { copy(anchors[at],anchors[anchor_count],32); }
        crypto_wipe(anchors[anchor_count],32);
    } else { return FS_BAD_ARGUMENT; }
    if (trust_persisted) {
        r=save_trust_store();
        if (r!=FS_OK) {
            copy(anchors,old_anchors,sizeof(anchors));
            anchor_count=old_count;
        }
    }
    crypto_wipe(old_anchors,sizeof(old_anchors));
    return r;
}
struct rotation {
    uint32_t sequence;
    unsigned old_index,new_index;
    unsigned char new_pin[32];
    bool retire;
};

static enum fs_result verify_rotation(const unsigned char *raw,size_t bytes,struct rotation *rotation)
{
    enum fs_result r=ensure_trust_loaded();
    if (r!=FS_OK) { return r; }
    uint32_t seq=0,flags=0;
    if (!package_rotate_format_valid(raw,bytes,&seq,&flags)) { return FS_CORRUPT; }
    if (seq<=trust_epoch) { return FS_ACCESS; }
    const unsigned char *old_key=raw+PACKAGE_ROTATE_HEADER,*new_key=raw+PACKAGE_ROTATE_HEADER+64;
    const unsigned char *old_sig=raw+PACKAGE_ROTATE_BODY,*new_sig=raw+PACKAGE_ROTATE_BODY+64;
    unsigned char old_pin[32],body_hash[32];
    digest(old_key,64,old_pin);
    digest(new_key,64,rotation->new_pin);
    if (crypto_equal(old_pin,rotation->new_pin,32)) { return FS_CORRUPT; }
    unsigned old_idx=anchor_index(old_pin);
    if (old_idx==anchor_count) { return FS_ACCESS; }
    digest(raw,PACKAGE_ROTATE_BODY,body_hash);
    if (!ecdsa_p256_verify(old_key,body_hash,old_sig,old_sig+32) ||
        !ecdsa_p256_verify(new_key,body_hash,new_sig,new_sig+32)) { return FS_CORRUPT; }
    bool retire=(flags&PACKAGE_ROTATE_RETIRE_OLD)!=0;
    unsigned new_idx=anchor_index(rotation->new_pin);
    if (!retire && new_idx==anchor_count && anchor_count==TRUST_PINS) { return FS_NO_NODES; }
    rotation->sequence=seq;rotation->old_index=old_idx;rotation->new_index=new_idx;rotation->retire=retire;
    return FS_OK;
}

enum fs_result package_rotate_bytes(const unsigned char *raw,size_t bytes)
{
    struct rotation rotation;
    enum fs_result r=data_writable_volume(NULL);
    if (r==FS_OK) { r=verify_rotation(raw,bytes,&rotation); }
    if (r!=FS_OK) { return r; }
    unsigned old_idx=rotation.old_index,new_idx=rotation.new_index;
    unsigned char prev_anchors[TRUST_PINS][32];
    copy(prev_anchors,anchors,sizeof(anchors));
    unsigned prev_count=anchor_count;
    uint64_t prev_epoch=trust_epoch;
    if (rotation.retire) {
        if (new_idx==anchor_count) {
            copy(anchors[old_idx],rotation.new_pin,32);
        } else {
            --anchor_count;
            if (old_idx!=anchor_count) { copy(anchors[old_idx],anchors[anchor_count],32); }
            crypto_wipe(anchors[anchor_count],32);
        }
    } else if (new_idx==anchor_count) {
        copy(anchors[anchor_count++],rotation.new_pin,32);
    }
    trust_epoch=rotation.sequence;
    r=save_trust_store();
    if (r!=FS_OK) {
        copy(anchors,prev_anchors,sizeof(anchors));
        anchor_count=prev_count;
        trust_epoch=prev_epoch;
    } else {
        audit_record(UOS_AUDIT_TRUST_ROTATION,0,0,(trust_epoch<<8)|(rotation.retire ? 3u : 2u));
    }
    crypto_wipe(prev_anchors,sizeof(prev_anchors));
    return r;
}
static enum fs_result rotation_read(const char *path,unsigned char raw[PACKAGE_ROTATE_BYTES])
{
    if (!path) { return FS_BAD_ARGUMENT; }
    uint32_t size=0;size_t got=0;
    enum fs_result r=vfs_file_size(path,&size);
    if (r!=FS_OK) { return r; }
    if (size!=PACKAGE_ROTATE_BYTES) { return FS_CORRUPT; }
    r=vfs_read(path,0,raw,PACKAGE_ROTATE_BYTES,&got);
    return r==FS_OK && got!=PACKAGE_ROTATE_BYTES ? FS_IO : r;
}
enum fs_result package_rotate_file(const char *path)
{
    unsigned char buf[PACKAGE_ROTATE_BYTES];
    enum fs_result r=rotation_read(path,buf);
    if (r==FS_OK) { r=package_rotate_bytes(buf,sizeof(buf)); }
    crypto_wipe(buf,sizeof(buf));
    return r;
}

static enum fs_result rotation_stage(const char *source)
{
    unsigned char raw[PACKAGE_ROTATE_BYTES];
    enum fs_result r=data_writable_volume(NULL);
    if (r==FS_OK) { r=rotation_read(source,raw); }
    struct rotation rotation;
    if (r==FS_OK) { r=verify_rotation(raw,sizeof(raw),&rotation); }
    if (r!=FS_OK) { return r; }
    if (!trust_persisted || (rotation.retire && rotation.new_index==anchor_count)) { return FS_ACCESS; }
    vfs_package_edit(true);
    r=vfs_write(rotation_path,raw,sizeof(raw));
    if (r==FS_OK) { r=vfs_data_sync(); }
    vfs_package_edit(false);
    if (r==FS_OK) { audit_record(UOS_AUDIT_TRUST_ROTATION,0,0,((uint64_t)rotation.sequence<<8)|1); }
    return r;
}

static enum fs_result rotation_staged(bool commit)
{
    unsigned char raw[PACKAGE_ROTATE_BYTES];
    vfs_package_edit(true);
    enum fs_result r=rotation_read(rotation_path,raw);
    vfs_package_edit(false);
    if (r!=FS_OK) { return r; }
    struct rotation rotation;
    r=verify_rotation(raw,sizeof(raw),&rotation);
    if (r!=FS_OK) { return r; }
    if (rotation.retire && rotation.new_index==anchor_count) { return FS_ACCESS; }
    if (!commit) {
        console_write("Rotation staged epoch=");console_u64(rotation.sequence);
        console_write(rotation.retire ? " action=retire\n" : " action=overlap\n");
        return FS_OK;
    }
    r=package_rotate_bytes(raw,sizeof(raw));
    if (r==FS_OK) {
        vfs_package_edit(true);
        (void)vfs_remove(rotation_path,false);
        vfs_package_edit(false);
    }
    return r;
}
static enum fs_result remove_package(const char *name);
enum fs_result package_refresh_file(const char *source,const char *index)
{ return open_catalog_and_run(source,index,NULL,CATALOG_REFRESH,NULL,NULL); }
enum fs_result package_install_release(const char *source,const char *index,const char *name,const char *version)
{
    enum fs_result r=data_writable_volume(NULL);
    if (r!=FS_OK) { return r; }
    if (!name || same(name,"@catalog")) { return install(source,index,NULL); }
    if (!version || !label(name,NAMES,false) || !label(version,VERSIONS,true)) {
        return FS_INVALID_PATH;
    }
    struct identity id={0};append(id.name,name);append(id.version,version);
    return install(source,index,&id);
}
enum fs_result package_remove_release(const char *name)
{
    if (!name || !label(name,NAMES,false)) { return FS_INVALID_PATH; }
    enum fs_result r=data_writable_volume(NULL);
    if (r!=FS_OK) { return r; }
    vfs_package_edit(true);r=remove_package(name);
    if (r==FS_OK) { (void)vfs_data_sync(); }
    vfs_package_edit(false);
    return r;
}

enum fs_result package_ui(unsigned op,unsigned index,const char *name,const char *version,
                          const unsigned char expected[32],struct uos_pkg_report *out)
{
    _Static_assert((int)UOS_PKG_PLAN_ROWS==(int)ACTIVE,"package plan report limit");
    struct package_query query={index,out,expected};
    if (op==UOS_REL_PKG_AVAILABLE) { return open_catalog_and_run(catalog_path,NULL,NULL,CATALOG_LIST,NULL,&query); }
    if (op==UOS_REL_PKG_INSTALLED) {
        struct registry registry;
        vfs_package_edit(true);
        enum fs_result r=load_registry(&registry);
        vfs_package_edit(false);
        if (r!=FS_OK) { return r; }
        for (unsigned i=0;i<ACTIVE;++i) {
            const struct release *app=&registry.apps[i];
            if (!app->id.name[0]) { continue; }
            if (*name) {
                if (!same(app->id.name,name)) { continue; }
                if (!same(app->id.version,version)) { return FS_AGAIN; }
            } else if (index) {
                --index;
                continue;
            }
            out->count=1;
            report_row(out->rows,&app->id,false);
            if (*name) {
                for (unsigned j=0;j<app->dep_count && out->count<UOS_PKG_PLAN_ROWS;++j) {
                    report_row(&out->rows[out->count++],&app->deps[j],false);
                }
            }
            copy(out->signer,registry.origins[i].signer,32);
            copy(out->catalog,registry.origins[i].catalog,32);
            return FS_OK;
        }
        return FS_NOT_FOUND;
    }
    if (!label(name,NAMES,false)) { return FS_INVALID_PATH; }
    if (!label(version,VERSIONS,true)) { return FS_INVALID_PATH; }
    if (op==UOS_REL_PKG_REMOVE || op==UOS_REL_PKG_ROLLBACK) {
        struct registry registry;
        vfs_package_edit(true);
        enum fs_result r=load_registry(&registry);
        vfs_package_edit(false);
        if (r!=FS_OK) { return r; }
        int installed=find(&registry,name);
        if (installed<0 || !same(registry.apps[installed].id.version,version)) { return FS_AGAIN; }
        if (op==UOS_REL_PKG_REMOVE) { return package_remove_release(name); }
        char prior[VERSIONS];
        r=data_writable_volume(NULL);
        if (r==FS_OK) {
            vfs_package_edit(true);r=rollback_package(name,prior);vfs_package_edit(false);
        }
        return r;
    }
    struct identity id={0};append(id.name,name);append(id.version,version);
    return open_catalog_and_run(catalog_path,NULL,&id,
        op==UOS_REL_PKG_PREVIEW ? CATALOG_PLAN : CATALOG_INSTALL,NULL,&query);
}

static bool package_trust(const struct app_args *args)
{
    if (ensure_trust_loaded()!=FS_OK) { return false; }
    const char *verb=args->bytes,*text=verb;
    if (!args->count || (args->count==1 && same(verb,"list"))) {
        static const char hex[]="0123456789abcdef";
        if (!anchor_count) { console_write("No package signing keys pinned.\n"); }
        for (unsigned i=0;i<anchor_count;++i) {
            for (unsigned j=0;j<32;++j) {
                console_putc(hex[anchors[i][j]>>4]);console_putc(hex[anchors[i][j]&15]);
            }
            console_write("\n");
        }
        if (trust_persisted || trust_epoch) {
            console_write("Trust store epoch=");console_u64(trust_epoch);
            console_write(trust_persisted ? " persisted=yes\n" : " persisted=no\n");
        }
        return true;
    }
    if (args->count==1 && same(verb,"save")) {
        enum fs_result r=package_trust_update(PACKAGE_TRUST_SAVE,NULL);
        console_write(r==FS_OK ? "Package trust store saved.\n" : ramfs_error(r));
        if (r!=FS_OK) { console_write("\n"); }
        return true;
    }
    if (args->count==1 && same(verb,"clear")) {
        enum fs_result r=package_trust_update(PACKAGE_TRUST_CLEAR,NULL);
        console_write(r==FS_OK ? "Package key pin cleared.\n" : ramfs_error(r));
        if (r!=FS_OK) { console_write("\n"); }
        return true;
    }
    bool add=args->count==2 && same(verb,"add"),drop=args->count==2 && same(verb,"drop");
    if (add || drop) { text=args->bytes+args->offset[1]; }
    else if (args->count!=1) { return false; }
    unsigned char pin[32];
    if (!trust_parse_digest(text,pin)) { return false; }
    if (drop) {
        enum fs_result r=package_trust_update(PACKAGE_TRUST_DROP,pin);
        if (r==FS_NOT_FOUND) { console_write("Package signing key was not pinned.\n");return true; }
        console_write(r==FS_OK ? "Package signing key removed.\n" : ramfs_error(r));
        if (r!=FS_OK) { console_write("\n"); }
    } else {
        enum fs_result r=package_trust_update(add ? PACKAGE_TRUST_ADD : PACKAGE_TRUST_SET,pin);
        if (r==FS_NO_NODES) { console_write("Package trust store is full.\n");return true; }
        console_write(r==FS_OK ? "Package signing key pinned.\n" : ramfs_error(r));
        if (r!=FS_OK) { console_write("\n"); }
    }
    return true;
}
static enum fs_result remove_package(const char *name)
{
    char slot_path[RAMFS_PATH_MAX];
    for (unsigned slot=1;slot<=2;++slot) {
        application_dir(slot_path,name,slot);
        if (slot_busy(slot_path)) { return FS_BUSY; }
    }
    struct registry state;enum fs_result result=load_registry(&state);
    if (result!=FS_OK) { return result; }
    int at=find(&state,name);
    if (at>=0) {
        state.apps[at]=(struct release){0};
        state.origins[at]=(struct provenance){0};
        if (!dependencies(&state)) { return FS_BUSY; }
        result=vfs_write(index_path,&state,sizeof(state));
        if (result!=FS_OK) { return result; }
        struct rollback_table rb;bool rb_exists=false;
        if (load_rollback(&rb,&rb_exists)==FS_OK && rb_exists && rb.prev[at].slot) {
            rb.prev[at]=(struct release){0};rb.origins[at]=(struct provenance){0};
            (void)save_rollback(&rb);
        }
    }
    result=clear_slot(name,1);
    return result==FS_OK ? clear_slot(name,2) : result;
}
static enum fs_result start(const char *name,const struct process_service_limits *limits,
                            const struct app_args *options)
{
    struct registry state;enum fs_result result=load_registry(&state);
    if (result!=FS_OK) { return result; }
    int at=find(&state,name);
    if (at<0) { return FS_NOT_FOUND; }
    const struct release *r=&state.apps[at];
    bool has_program=false;
    bool sandboxed=false;
    for (unsigned i=0;i<r->file_count;++i) {
        has_program|=same(r->files[i].name,"main.elf");
        sandboxed|=same(r->files[i].name,"sandbox.bin");
    }
    if (!has_program) { return FS_UNSUPPORTED; }
    for (unsigned i=0;i<ACTIVE;++i) {
        if (!state.apps[i].slot) { continue; }
        result=verify_release(&state.apps[i]);
        if (result!=FS_OK) { return result; }
    }
    result=check_release_compat(r);
    if (result!=FS_OK) { return result; }
    struct app_args args={.count=1};
    member_path(args.bytes,r,"main.elf");args.used=(unsigned)length(args.bytes)+1;
    struct process_service_limits confined;
    if (sandboxed) {
        if (!limits || !limits->uid) { return FS_ACCESS; }
        unsigned char raw[PACKAGE_SANDBOX_BYTES+1];
        char policy[RAMFS_PATH_MAX];size_t got;
        member_path(policy,r,"sandbox.bin");
        if (vfs_read(policy,0,raw,sizeof(raw),&got)!=FS_OK || !package_sandbox_valid(raw,got)) { return FS_CORRUPT; }
        confined=*limits;
        confined.permissions&=package_u32_le(raw+8)&~(UOS_ALLOW_FD_PASS|UOS_ALLOW_SPAWN);
        copy(confined.sandbox_root,raw+12,sizeof(confined.sandbox_root));
        copy(confined.sandbox_peer,raw+108,4);
        confined.sandbox_port=(uint16_t)(raw[112]|raw[113]<<8);
        confined.sandbox_interface=raw[114];
        limits=&confined;
    }
    if (!limits) { return process_exec(&args)==0 ? FS_OK : FS_IO; }
    for (unsigned i=5;i<options->count;++i) {
        const char *arg=options->bytes+options->offset[i];
        size_t bytes=length(arg)+1;
        if (bytes>sizeof(args.bytes)-args.used) { return FS_PATH_TOO_LONG; }
        args.offset[args.count++]=args.used;
        copy(args.bytes+args.used,arg,bytes);
        args.used+=(unsigned)bytes;
    }
    return process_service_start_limited(&args,name,NULL,limits) ? FS_OK : FS_IO;
}
static void print_hash(const unsigned char digest[32])
{
    static const char hex[]="0123456789abcdef";
    unsigned any=0;
    for (unsigned i=0;i<32;++i) { any|=digest[i]; }
    if (!any) { console_write("unknown");return; }
    for (unsigned i=0;i<32;++i) {
        console_putc(hex[digest[i]>>4]);console_putc(hex[digest[i]&15]);
    }
}

static enum fs_result package_provenance(const char *name,bool verify)
{
    struct registry state;
    enum fs_result result=load_registry(&state);
    if (result!=FS_OK) { return result; }
    if (name && find(&state,name)<0) { return FS_NOT_FOUND; }
    for (unsigned i=0;i<ACTIVE;++i) {
        const struct release *r=&state.apps[i];
        if (!r->slot || (name && !same(name,r->id.name))) { continue; }
        console_write("Package ");console_write(r->id.name);console_write(" ");console_write(r->id.version);
        console_write(" signer=");print_hash(state.origins[i].signer);
        console_write(" catalog_sha256=");print_hash(state.origins[i].catalog);console_write("\n");
        for (unsigned f=0;f<r->file_count;++f) {
            char path[RAMFS_PATH_MAX];member_path(path,r,r->files[f].name);
            console_write(path);console_write(" sha256=");print_hash(r->files[f].digest);
            if (verify) {
                enum fs_result checked=verify_member(path,&r->files[f]);
                console_write(checked==FS_OK ? " verified" : checked==FS_CORRUPT ? " MISMATCH" : " unreadable");
                if (result==FS_OK && checked!=FS_OK) { result=checked; }
            }
            console_write("\n");
        }
    }
    return result;
}
static bool package_command_impl(const char *verb,const char *arguments,const struct block_device *rescue_disk)
{
    bool trust=same(verb,"pkgtrust"),apply=same(verb,"pkginstall"),list=same(verb,"pkglist");
    bool run=same(verb,"pkgstart"),remove=same(verb,"pkgremove"),path=same(verb,"pkgpath");
    bool refresh=same(verb,"pkgrefresh"),rotate=same(verb,"pkgrotate");
    bool service=same(verb,"pkgservice");
    bool plan=same(verb,"pkgplan"),import=same(verb,"pkgimport");
    bool info=same(verb,"pkginfo"),verify=same(verb,"pkgverify");
    bool rollback=same(verb,"pkgrollback");
    while (*arguments==' ') { ++arguments; }
    if (same(verb,"pkgprune")) {
        if (!*arguments) {
            uint64_t reclaimed=0;unsigned kept_rb=0,kept_busy=0;
            enum fs_result r=data_writable_volume(NULL);
            if (r==FS_OK) {
                vfs_package_edit(true);
                r=cleanup_unused(&reclaimed,&kept_rb,&kept_busy);
                vfs_package_edit(false);
            }
            if (r==FS_OK) {
                console_write("Package cleanup complete: bytes_reclaimed=");console_u64(reclaimed);
                console_write(" kept_rollback=");console_u64(kept_rb);
                console_write(" kept_busy=");console_u64(kept_busy);console_write("\n");
            } else { console_write("Package operation failed: ");console_write(ramfs_error(r));console_write("\n"); }
            return true;
        }
        uint64_t reclaimed=0;
        enum fs_result r=label(arguments,NAMES,false) ? data_writable_volume(NULL) : FS_INVALID_PATH;
        if (r==FS_OK) {
            vfs_package_edit(true);
            r=prune_package(arguments,&reclaimed);
            vfs_package_edit(false);
        }
        if (r==FS_OK) {
            console_write("Inactive package slot reclaimed (bytes_reclaimed=");
            console_u64(reclaimed);console_write(").\n");
        } else { console_write("Package operation failed: ");console_write(ramfs_error(r));console_write("\n"); }
        return true;
    }
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
    if (same(verb,"pkgfreshcut")) {
        freshness_cut=true;
        bool handled=package_command("pkgrefresh",arguments);
        freshness_cut=false;
        return handled;
    }
    if (same(verb,"pkginstallcut")) {
        if (arguments[0]<'1' || arguments[0]>'3' || arguments[1]!=' ') {
            console_write("Usage: pkginstallcut BOUNDARY REPO NAME VERSION\n");return true;
        }
        install_cut=(unsigned)(arguments[0]-'0');
        bool handled=package_command("pkginstall",arguments+2);
        install_cut=0;
        return handled;
    }
#endif
    if (!trust && !apply && !list && !run && !remove && !path && !refresh && !rotate && !service && !plan && !import && !info && !verify && !rollback) { return false; }
    struct app_args args={0};
    if (*arguments && !app_args_parse(arguments,&args)) { goto usage; }
    if (trust) {
        if (package_trust(&args)) { return true; }
        goto usage;
    }
    if (list && args.count==1) {
        char source[RAMFS_PATH_MAX];bool dir=false;
        enum fs_result result=FS_OK;
        if (same(args.bytes,"available")) { append(source,catalog_path); }
        else if (args.bytes[0]!='/') { goto usage; }
        else {
            result=vfs_resolve("/",args.bytes,source,&dir);
            if (result==FS_OK && dir) { result=FS_IS_DIR; }
        }
        if (result==FS_OK) { result=open_catalog_and_run(source,NULL,NULL,CATALOG_LIST,NULL,NULL); }
        if (result!=FS_OK) {
            console_write("Package operation failed: ");console_write(ramfs_error(result));console_write("\n");
        }
        return true;
    }
    struct vfs_volume_info volume;
    enum fs_result result=vfs_volume_info("/data",&volume);
    if (result!=FS_OK || (volume.version!=5 && volume.version!=7)) {
        console_write("Package installer requires mounted persistent /data.\n");return true;
    }
    const char *name=args.bytes;
    if (rotate) {
        bool stage=args.count==2 && same(name,"stage");
        bool status=args.count==1 && same(name,"status");
        if (status || (args.count==1 && same(name,"commit"))) { result=rotation_staged(!status); }
        else {
            const char *path_arg=stage ? args.bytes+args.offset[1] : args.bytes;
            if ((!stage && args.count!=1) || path_arg[0]!='/') { goto usage; }
            char source[RAMFS_PATH_MAX];bool dir=false;
            result=vfs_resolve("/",path_arg,source,&dir);
            if (result==FS_OK && dir) { result=FS_IS_DIR; }
            if (result==FS_OK) { result=stage ? rotation_stage(source) : package_rotate_file(source); }
        }
        if (result==FS_OK) {
            if (stage) { console_write("Package rotation staged.\n"); }
            else if (!status) { console_write("Package signing key rotated epoch=");console_u64(trust_epoch);console_write("\n"); }
            if (!status) { (void)audit_flush(); }
        }
    } else if (refresh) {
        if (args.count!=1 && args.count!=2) { goto usage; }
        if (args.bytes[0]!='/') { goto usage; }
        char source[RAMFS_PATH_MAX],index[RAMFS_PATH_MAX];bool dir=false;
        const char *index_path_arg=args.count==2 ? args.bytes+args.offset[1] : NULL;
        result=vfs_resolve("/",args.bytes,source,&dir);
        if (result==FS_OK && dir) { result=FS_IS_DIR; }
        if (result==FS_OK && index_path_arg) {
            result=vfs_resolve("/",index_path_arg,index,&dir);
            if (result==FS_OK && dir) { result=FS_IS_DIR; }
        }
        if (result==FS_OK) { result=package_refresh_file(source,index_path_arg ? index : NULL); }
    } else if (apply || plan || import) {
        if (args.count!=3 && (args.count!=4 || import || rescue_disk)) { goto usage; }
        name=args.bytes+args.offset[1];const char *version=args.bytes+args.offset[2];
        bool cached=!rescue_disk && !import && same(args.bytes,"@catalog");
        if (!label(name,NAMES,false) || !label(version,VERSIONS,true) || !name[0] ||
            (!cached && args.bytes[0]!='/')) { goto usage; }
        struct identity id={0};append(id.name,name);append(id.version,version);
        char source[RAMFS_PATH_MAX],index[RAMFS_PATH_MAX];bool dir=false;
        const char *index_path_arg=args.count==4 ? args.bytes+args.offset[3] : NULL;
        result=FS_OK;
        if (cached) { append(source,catalog_path); }
        else {
            result=vfs_resolve("/",args.bytes,source,&dir);
            if (result==FS_OK && dir) { result=FS_IS_DIR; }
        }
        if (result==FS_OK && index_path_arg) {
            result=vfs_resolve("/",index_path_arg,index,&dir);
            if (result==FS_OK && dir) { result=FS_IS_DIR; }
        }
        if (result==FS_OK && rescue_disk) {
            const char *p=source;
            const char *prefix=source[1]=='b' ? "/boot/" : "/exchange/";
            while (*prefix && *prefix==*p) { ++prefix;++p; }
            if (*prefix) { result=FS_ACCESS; }
        }
        if (result==FS_OK) {
            enum catalog_action action=plan ? CATALOG_PLAN : import ? CATALOG_IMPORT : CATALOG_INSTALL;
            result=open_catalog_and_run(source,index_path_arg ? index : NULL,&id,action,rescue_disk,NULL);
        }
        if (result==FS_OK && apply) { console_write("Package ready ");console_write(name);console_write(" ");console_write(version);console_write("\n"); }
    } else if (info || verify) {
        if (args.count>1 || (args.count && !label(name,NAMES,false))) { goto usage; }
        vfs_package_edit(true);
        result=package_provenance(args.count ? name : NULL,verify);
        vfs_package_edit(false);
        if (verify && result==FS_OK) { console_write("Package verification passed.\n"); }
    } else if (list) {
        if (args.count) { goto usage; }
        struct registry state;result=load_registry(&state);
        if (result==FS_OK) {
            bool found=false;
            for (unsigned i=0;i<ACTIVE;++i) {
                const struct release *r=&state.apps[i];
                if (!r->slot) { continue; }
                found=true;console_write(r->id.name);console_write(" ");console_write(r->id.version);console_write("\n");
            }
            if (!found) { console_write("No installed packages.\n"); }
        }
    } else if (service) {
        struct process_service_limits limits={0};
        if (args.count<5 || !label(name,NAMES,false) ||
            !app_args_uint(args.bytes+args.offset[1],UINT32_MAX,&limits.uid) || !limits.uid ||
            !app_args_uint(args.bytes+args.offset[2],UINT32_MAX,&limits.gid) || !limits.gid ||
            !app_args_uint(args.bytes+args.offset[3],UINT32_MAX,&limits.pages) || !limits.pages ||
            !app_args_uint(args.bytes+args.offset[4],UOS_POLICY_ALL,&limits.permissions)) { goto usage; }
        result=start(name,&limits,&args);
        if (result==FS_OK) { console_write("Package service started.\n"); }
    } else {
        if (args.count!=1 || !label(name,NAMES,false)) { goto usage; }
        if (run) { result=start(name,NULL,NULL); }
        else if (rollback) {
            char version[VERSIONS]={0};
            result=data_writable_volume(NULL);
            if (result==FS_OK) {
                vfs_package_edit(true);
                result=rollback_package(name,version);
                vfs_package_edit(false);
            }
            if (result==FS_OK) {
                console_write("Package rolled back ");console_write(name);
                console_write(" ");console_write(version);console_write("\n");
            }
        } else if (path) {
            char out[RAMFS_PATH_MAX];result=package_path(name,out);
            if (result==FS_OK) { console_write(out);console_write("\n"); }
        } else {
            vfs_package_edit(true);result=remove_package(name);
            if (result==FS_OK) { (void)vfs_data_sync(); }
            vfs_package_edit(false);
            if (result==FS_OK) { console_write("Package removed ");console_write(name);console_write("\n"); }
        }
    }
    if (result!=FS_OK) {
        console_write("Package operation failed: ");console_write(ramfs_error(result));console_write("\n");
    }
    return true;
usage:
    console_write("pkgtrust [list|clear|save|[add|drop] SHA-256] | pkgrotate PATH|stage PATH|status|commit\n");
    console_write("pkgrefresh <repository> [INDEX.SIG|DISCOVER.SIG] | pkginstall <repository|@catalog> <name> <version> [SIG]\n");
    console_write("pkglist [<repository>|available] | pkgpath <name> | pkgstart <name> | pkgremove <name>\n");
    console_write("pkgplan <repository|@catalog> NAME VERSION [SIG] | pkgimport <bundle> NAME VERSION\n");
    console_write("pkginfo [NAME] | pkgverify [NAME] | pkgprune [NAME] | pkgrollback <name>\n");
    console_write("pkgservice NAME UID GID PAGES MASK [arguments]\n");
    return true;
}

bool package_command(const char *verb,const char *arguments)
{
    return package_command_impl(verb,arguments,NULL);
}

void package_rescue_install(const char *arguments,const struct block_device *device)
{
    (void)package_command_impl("pkginstall",arguments,device);
}
