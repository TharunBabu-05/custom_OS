#include "package_internal.h"
#include "console.h"
#include "crypto.h"
#include "ecdsa.h"
#include "package_format.h"
#include "sha256.h"
#include "trust_time.h"
#include "vfs.h"
#include "security_audit.h"

static const char root[]="/data/.pkg",trust_path[]="/data/.pkg/trust",
                  rotation_path[]="/data/.pkg/rotation";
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

uint64_t package_trust_epoch(void) { return trust_epoch; }
static bool same(const char *a,const char *b) { while (*a && *a==*b) { ++a;++b; }return *a==*b; }
static void copy(void *to,const void *from,size_t n)
{
    unsigned char *a=to;const unsigned char *b=from;
    while (n--) { *a++=*b++; }
}
static void digest(const void *p,size_t n,unsigned char out[32])
{
    struct sha256 sum;sha256_init(&sum);sha256_update(&sum,p,n);sha256_final(&sum,out);
}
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
    enum fs_result result=package_data_writable_volume(NULL);
    if (result!=FS_OK) { return result; }
    struct pkg_trust_file store={.magic={'O','U','R','O','S','T','R','1'},.version=1,
        .count=anchor_count,.epoch=trust_epoch};
    for (unsigned i=0;i<anchor_count;++i) { copy(store.pins[i],anchors[i],32); }
    vfs_package_edit(true);
    result=vfs_mkdir(root);
    if (result==FS_OK || result==FS_EXISTS) {
        package_set_private_mode(root,0700);
        result=vfs_write(trust_path,&store,sizeof(store));
        if (result==FS_OK) { package_set_private_mode(trust_path,0600);result=vfs_data_sync(); }
    }
    vfs_package_edit(false);
    crypto_wipe(&store,sizeof(store));
    if (result==FS_OK) { trust_loaded=true;trust_persisted=true; }
    return result;
}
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
    enum fs_result r=package_data_writable_volume(NULL);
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

enum fs_result package_rotation_stage(const char *source)
{
    unsigned char raw[PACKAGE_ROTATE_BYTES];
    enum fs_result r=package_data_writable_volume(NULL);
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

enum fs_result package_rotation_staged(bool commit)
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
bool package_trust_command(const struct app_args *args)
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
