#include "accounts.h"
#include "app_args.h"
#include "console.h"
#include "cpu.h"
#include "crypto.h"
#include "rng200.h"
#include "vfs.h"
#include <string.h>

enum { ACCOUNT_LIMIT=8 };
static const char path[]="/data/.passwd";
struct record {
    char name[UOS_ACCOUNT_NAME];
    uint32_t uid,gid,capabilities,reserved;
    unsigned char salt[16],digest[32];
};
struct database { char magic[8];struct record records[ACCOUNT_LIMIT]; };
_Static_assert(sizeof(struct record)==88,"account database record layout");
static uint64_t next_attempt;
static bool same(const char *a,const char *b)
{ while (*a && *a==*b) { ++a;++b; }return *a==*b; }

static bool valid_name(const char *s)
{
    unsigned i=0;
    for (;i<UOS_ACCOUNT_NAME && s[i];++i) {
        char c=s[i];
        if (!((c>='a' && c<='z') || c=='_' || (i && c>='0' && c<='9'))) { return false; }
    }
    return i && i<UOS_ACCOUNT_NAME;
}

static bool load(struct database *db,bool allow_empty)
{
    size_t bytes=0;
    unsigned uid,gid;
    fs_get_identity(&uid,&gid);
    vfs_identity(0,0);
    vfs_account_edit(true);
    enum fs_result result=vfs_read(path,0,db,sizeof(*db),&bytes);
    uint32_t file_bytes=0;
    if (result==FS_OK) { result=vfs_file_size(path,&file_bytes); }
    vfs_account_edit(false);
    vfs_identity(uid,gid);
    if (result==FS_NOT_FOUND && allow_empty) {
        *db=(struct database){.magic={'O','U','R','O','S','A','C','1'}};return true;
    }
    if (result!=FS_OK || file_bytes!=sizeof(*db) || bytes!=sizeof(*db) || !crypto_equal(db->magic,"OUROSAC1",8)) { return false; }
    for (unsigned i=0;i<ACCOUNT_LIMIT;++i) {
        const struct record *r=&db->records[i];
        if (!r->name[0]) {
            if (!crypto_equal(r,&(struct record){0},sizeof(*r))) { return false; }
            continue;
        }
        if (!valid_name(r->name) || !r->uid || !r->gid || r->reserved || r->capabilities&~UOS_POLICY_ALL) { return false; }
        for (unsigned j=0;j<i;++j) {
            if (same(r->name,db->records[j].name) || r->uid==db->records[j].uid) { return false; }
        }
    }
    return true;
}

bool accounts_authenticate(const char *username,const void *pass,size_t bytes,struct uos_credentials *out)
{
    uint64_t now=timer_ticks(),hz=timer_frequency();
    if (!hz || now<next_attempt || !out || !valid_name(username)) { return false; }
    next_attempt=now+hz;
    struct database db;
    unsigned char digest[32],dummy[16]={0};
    const struct record *match=NULL;
    if (load(&db,false)) {
        for (unsigned i=0;i<ACCOUNT_LIMIT;++i) {
            if (same(username,db.records[i].name)) { match=&db.records[i];break; }
        }
    }
    bool ok=account_password_hash(pass,bytes,match ? match->salt : dummy,digest) &&
        match && crypto_equal(digest,match->digest,sizeof(digest));
    if (ok) { *out=(struct uos_credentials){.uid=match->uid,.gid=match->gid,.capabilities=match->capabilities}; }
    crypto_wipe(digest,sizeof(digest));crypto_wipe(&db,sizeof(db));return ok;
}

bool accounts_lookup(const char *username,struct uos_credentials *out)
{
    struct database db={0};
    bool found=false;
    if (valid_name(username) && load(&db,false)) {
        for (unsigned i=0;i<ACCOUNT_LIMIT;++i) {
            const struct record *r=&db.records[i];
            if (!same(r->name,username)) { continue; }
            *out=(struct uos_credentials){.uid=r->uid,.gid=r->gid,.capabilities=r->capabilities};
            found=true;break;
        }
    }
    crypto_wipe(&db,sizeof(db));return found;
}

bool accounts_command(const char *line)
{
    const char *verb="accountadd",*end=line;
    while (*verb && *verb==*end) { ++verb;++end; }
    if (*verb || (*end && *end!=' ')) { return false; }
    struct app_args args;
    unsigned uid,gid,capabilities;
    if (!app_args_parse(line,&args) || args.count!=5 || !valid_name(args.bytes+args.offset[1]) ||
        !app_args_uint(args.bytes+args.offset[2],UINT32_MAX,&uid) || !uid ||
        !app_args_uint(args.bytes+args.offset[3],UINT32_MAX,&gid) || !gid ||
        !app_args_uint(args.bytes+args.offset[4],UOS_POLICY_ALL,&capabilities)) {
        console_write("Usage: accountadd NAME UID GID CAPABILITY_MASK\n");return true;
    }
    struct database db;
    if (!vfs_data_mounted() || !load(&db,true)) {
        console_write("Account database unavailable or invalid.\n");return true;
    }
    const char *name=args.bytes+args.offset[1];
    struct record *slot=NULL;
    for (unsigned i=0;i<ACCOUNT_LIMIT;++i) {
        struct record *r=&db.records[i];
        if (!r->name[0] && !slot) { slot=r; }
        if (r->uid==uid || same(r->name,name)) {
            crypto_wipe(&db,sizeof(db));console_write("Account name or UID already in use.\n");return true;
        }
    }
    unsigned char pass[UOS_PASSWORD_MAX],confirm[UOS_PASSWORD_MAX];
    size_t bytes=0,again=0;
    bool ok=false;
    if (slot && platform_random_bytes(slot->salt,sizeof(slot->salt))==BLOCK_OK) {
        console_write("New account password: ");
        bool first=console_read_secret(pass,sizeof(pass),&bytes);
        console_write("\nRepeat password: ");
        bool second=console_read_secret(confirm,sizeof(confirm),&again);
        console_write("\n");
        if (first && second && bytes>=8 && bytes==again && crypto_equal(pass,confirm,bytes) &&
            account_password_hash(pass,bytes,slot->salt,slot->digest)) {
            for (unsigned i=0;name[i];++i) { slot->name[i]=name[i]; }
            slot->uid=uid;slot->gid=gid;slot->capabilities=capabilities;
            vfs_account_edit(true);
            ok=vfs_write(path,&db,sizeof(db))==FS_OK && vfs_data_sync()==FS_OK;
            vfs_account_edit(false);
        }
    }
    crypto_wipe(pass,sizeof(pass));crypto_wipe(confirm,sizeof(confirm));crypto_wipe(&db,sizeof(db));
    console_write(ok ? "Account added.\n" : "Account creation failed.\n");return true;
}
