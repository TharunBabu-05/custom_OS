#ifndef OS_PACKAGE_FORMAT_H
#define OS_PACKAGE_FORMAT_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
enum { PACKAGE_NAME_BYTES=17,PACKAGE_VERSION_BYTES=16,PACKAGE_PATH_BYTES=24,
       PACKAGE_FILES=4,PACKAGE_DEPS=3,PACKAGE_RELEASES_V1=8,PACKAGE_RELEASES=16,
       PACKAGE_MEMBER_MAX=32768,PACKAGE_MEMBER_MAX_V2=49152,PACKAGE_CATALOG_MAX=65536,
       PACKAGE_HEADER_BYTES=80,PACKAGE_SIGNATURE_BYTES=64 };
#define PACKAGE_MAGIC "OUROSRP1"
#define PACKAGE_MAGIC_V2 "OUROSRP2"
#define PACKAGE_INDEX_MAGIC "OUROSIX1"
#define PACKAGE_INDEX_V2_MAGIC "OUROSIX2"
enum { PACKAGE_INDEX_LENGTH=8,PACKAGE_INDEX_DIGEST=16,PACKAGE_INDEX_KEY=48,
       PACKAGE_INDEX_HEADER=112,PACKAGE_INDEX_BYTES=176 };
enum { PACKAGE_DISCOVERY_MAX=8,PACKAGE_DISCOVERY_PATH=56,PACKAGE_DISCOVERY_KEY=16,
       PACKAGE_DISCOVERY_HEADER=80,PACKAGE_DISCOVERY_ROW=96,
       PACKAGE_DISCOVERY_KIND_CATALOG=1,
       PACKAGE_DISCOVERY_BYTES_MAX=PACKAGE_DISCOVERY_HEADER+PACKAGE_DISCOVERY_MAX*PACKAGE_DISCOVERY_ROW+PACKAGE_SIGNATURE_BYTES };
enum package_arch {
    PACKAGE_ARCH_ANY=0,
    PACKAGE_ARCH_AARCH64=1,
    PACKAGE_ARCH_X86_64=2,
    PACKAGE_ARCH_RISCV64=3,
    PACKAGE_ARCH_MAX=3
};

static inline unsigned package_host_arch(void)
{
#if defined(__x86_64__)
    return PACKAGE_ARCH_X86_64;
#elif defined(__riscv) && __riscv_xlen==64
    return PACKAGE_ARCH_RISCV64;
#else
    return PACKAGE_ARCH_AARCH64;
#endif
}

static inline const char *package_arch_name(unsigned arch)
{
    static const char *const names[]={"any","aarch64","x86_64","riscv64"};
    return arch<=PACKAGE_ARCH_MAX ? names[arch] : NULL;
}

static inline bool package_arch_parse(const char *text,unsigned *out)
{
    static const struct { const char *name;unsigned arch; } table[]={
        {"any",PACKAGE_ARCH_ANY},{"aarch64",PACKAGE_ARCH_AARCH64},{"arm64",PACKAGE_ARCH_AARCH64},
        {"x86_64",PACKAGE_ARCH_X86_64},{"amd64",PACKAGE_ARCH_X86_64},
        {"riscv64",PACKAGE_ARCH_RISCV64},{"rv64",PACKAGE_ARCH_RISCV64}
    };
    if (!text || !out) { return false; }
    for (unsigned i=0;i<sizeof(table)/sizeof(*table);++i) {
        const char *a=text,*b=table[i].name;
        while (*a && *a==*b) { ++a;++b; }
        if (*a==*b) { *out=table[i].arch;return true; }
    }
    return false;
}

static inline uint16_t package_arch_elf_machine(unsigned arch)
{
    if (arch==PACKAGE_ARCH_AARCH64) { return 183u; }
    if (arch==PACKAGE_ARCH_X86_64) { return 62u; }
    if (arch==PACKAGE_ARCH_RISCV64) { return 243u; }
    return 0;
}

static inline unsigned package_arch_from_elf_machine(uint16_t machine)
{
    if (machine==183u) { return PACKAGE_ARCH_AARCH64; }
    if (machine==62u) { return PACKAGE_ARCH_X86_64; }
    if (machine==243u) { return PACKAGE_ARCH_RISCV64; }
    return PACKAGE_ARCH_ANY;
}

static inline bool package_discovery_path_valid(const char *path,size_t cap)
{
    if (!path || cap<3 || path[0]!='/') { return false; }
    size_t n=0;
    while (n<cap && path[n]) {
        unsigned char c=(unsigned char)path[n];
        bool ok=(c>='a' && c<='z') || (c>='A' && c<='Z') || (c>='0' && c<='9') ||
            c=='/' || c=='.' || c=='-' || c=='_';
        if (!ok || (c=='/' && n && path[n-1]=='/') ||
            (c=='.' && path[n+1]=='.')) { return false; }
        ++n;
    }
    return n>=2 && n<cap && path[n-1]!='/';
}

static inline uint32_t package_u32_le(const unsigned char *p)
{ return (uint32_t)p[0]|((uint32_t)p[1]<<8)|((uint32_t)p[2]<<16)|((uint32_t)p[3]<<24); }

static inline void package_put_u32_le(unsigned char *p,uint32_t v)
{
    p[0]=(unsigned char)v;p[1]=(unsigned char)(v>>8);
    p[2]=(unsigned char)(v>>16);p[3]=(unsigned char)(v>>24);
}

static inline bool package_discovery_row_valid(const unsigned char *row,unsigned *arch_out,
                                               uint32_t *bytes_out,char path_out[PACKAGE_DISCOVERY_PATH])
{
    if (!row || row[0]>PACKAGE_ARCH_MAX || row[1]!=PACKAGE_DISCOVERY_KIND_CATALOG || row[2] || row[3]) {
        return false;
    }
    uint32_t size=package_u32_le(row+4);
    if (size<PACKAGE_HEADER_BYTES+PACKAGE_SIGNATURE_BYTES || size>PACKAGE_CATALOG_MAX) { return false; }
    char path[PACKAGE_DISCOVERY_PATH];
    size_t len=0;
    while (len<PACKAGE_DISCOVERY_PATH && row[40+len]) {
        path[len]=(char)row[40+len];++len;
    }
    if (len<2 || len>=PACKAGE_DISCOVERY_PATH) { return false; }
    path[len]=0;
    for (size_t i=len+1;i<PACKAGE_DISCOVERY_PATH;++i) { if (row[40+i]) { return false; } }
    if (!package_discovery_path_valid(path,PACKAGE_DISCOVERY_PATH)) { return false; }
    if (arch_out) { *arch_out=row[0]; }
    if (bytes_out) { *bytes_out=size; }
    if (path_out) {
        for (size_t i=0;i<=len;++i) { path_out[i]=path[i]; }
    }
    return true;
}

static inline bool package_discovery_select(const unsigned char *raw,size_t bytes,unsigned host_arch,
                                            unsigned *best_row_out)
{
    if (!raw || bytes<PACKAGE_DISCOVERY_HEADER+PACKAGE_SIGNATURE_BYTES) { return false; }
    static const char magic[]=PACKAGE_INDEX_V2_MAGIC;
    for (unsigned i=0;i<8;++i) { if (raw[i]!=(unsigned char)magic[i]) { return false; } }
    unsigned count=raw[8];
    if (!count || count>PACKAGE_DISCOVERY_MAX) { return false; }
    for (unsigned i=9;i<16;++i) { if (raw[i]) { return false; } }
    if (bytes!=PACKAGE_DISCOVERY_HEADER+(size_t)count*PACKAGE_DISCOVERY_ROW+PACKAGE_SIGNATURE_BYTES) {
        return false;
    }
    unsigned best=PACKAGE_DISCOVERY_MAX,fallback=PACKAGE_DISCOVERY_MAX;
    for (unsigned i=0;i<count;++i) {
        const unsigned char *row=raw+PACKAGE_DISCOVERY_HEADER+(size_t)i*PACKAGE_DISCOVERY_ROW;
        unsigned arch=0;
        if (!package_discovery_row_valid(row,&arch,NULL,NULL)) { return false; }
        if (arch==host_arch && best==PACKAGE_DISCOVERY_MAX) { best=i; }
        else if (arch==PACKAGE_ARCH_ANY && fallback==PACKAGE_DISCOVERY_MAX) { fallback=i; }
    }
    if (best==PACKAGE_DISCOVERY_MAX) { best=fallback; }
    if (best_row_out) { *best_row_out=best; }
    return true;
}

#define PACKAGE_ROTATE_MAGIC "OUROSKR1"
#define PACKAGE_RELEASE_MAGIC "OUROSOS1"
enum {
    PACKAGE_ROTATE_HEADER=16,
    PACKAGE_ROTATE_BODY=PACKAGE_ROTATE_HEADER+128,
    PACKAGE_ROTATE_BYTES=PACKAGE_ROTATE_BODY+128,
    PACKAGE_ROTATE_RETIRE_OLD=1u,
    PACKAGE_RELEASE_HEADER=80,
    PACKAGE_RELEASE_FILES=12,
    PACKAGE_RELEASE_PATH=24,
    PACKAGE_RELEASE_ROW=PACKAGE_RELEASE_PATH+4+32,
    PACKAGE_RELEASE_MAX_BYTES=2u*1024u*1024u
};

static inline bool package_rotate_format_valid(const unsigned char *raw,size_t bytes,
                                               uint32_t *seq_out,uint32_t *flags_out)
{
    if (!raw || bytes!=PACKAGE_ROTATE_BYTES) { return false; }
    static const char magic[]=PACKAGE_ROTATE_MAGIC;
    for (unsigned i=0;i<8;++i) { if (raw[i]!=(unsigned char)magic[i]) { return false; } }
    uint32_t seq=package_u32_le(raw+8),flags=package_u32_le(raw+12);
    if (!seq || (flags&~PACKAGE_ROTATE_RETIRE_OLD)) { return false; }
    bool same_key=true;
    for (unsigned i=0;i<64;++i) {
        if (raw[PACKAGE_ROTATE_HEADER+i]!=raw[PACKAGE_ROTATE_HEADER+64+i]) { same_key=false;break; }
    }
    if (same_key) { return false; }
    if (seq_out) { *seq_out=seq; }
    if (flags_out) { *flags_out=flags; }
    return true;
}

static inline bool package_release_path_valid(const char *path,size_t cap)
{
    if (!path || cap<2 || !path[0] || path[0]=='/') { return false; }
    unsigned slashes=0,seg=0;
    size_t n=0;
    for (;n<cap && path[n];++n) {
        unsigned char c=(unsigned char)path[n];
        if (c=='/') {
            if (!seg || slashes) { return false; }
            ++slashes;seg=0;continue;
        }
        bool ok=(c>='a' && c<='z') || (c>='A' && c<='Z') || (c>='0' && c<='9') ||
            (seg && (c=='.' || c=='-' || c=='_'));
        if (!ok || (c=='.' && path[n+1]=='.') || ++seg>12) { return false; }
    }
    if (!seg || n==cap) { return false; }
    return true;
}
#endif
