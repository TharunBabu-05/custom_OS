#include "ecdsa.h"
#include "p256.h"
#include "crypto.h"
#include <stdint.h>

struct scalar { uint32_t v[8]; };
static const struct scalar order={{0xfc632551,0xf3b9cac2,0xa7179e84,0xbce6faad,0xffffffff,0xffffffff,0,0xffffffff}};
static const struct scalar one={{1}};
static struct scalar decode(const unsigned char in[32])
{
    struct scalar out;
    for (unsigned i=0;i<8;++i) {
        const unsigned char *p=in+28-4*i;
        out.v[i]=(uint32_t)p[0]<<24|(uint32_t)p[1]<<16|(uint32_t)p[2]<<8|p[3];
    }
    return out;
}
static void encode(const struct scalar *value,unsigned char out[32])
{
    for (unsigned i=0;i<32;++i) { out[31-i]=(unsigned char)(value->v[i/4]>>(8*(i%4))); }
}
static uint32_t subtract(struct scalar *out,const struct scalar *a,const struct scalar *b)
{
    uint64_t borrow=0;
    for (unsigned i=0;i<8;++i) {
        uint64_t diff=(uint64_t)a->v[i]-b->v[i]-borrow;
        out->v[i]=(uint32_t)diff;borrow=diff>>63;
    }
    return (uint32_t)borrow;
}
static struct scalar reduce(const struct scalar *value)
{
    struct scalar diff;
    return subtract(&diff,value,&order) ? *value : diff;
}
static struct scalar add(const struct scalar *a,const struct scalar *b)
{
    struct scalar sum,diff;uint64_t carry=0;
    for (unsigned i=0;i<8;++i) {
        uint64_t n=(uint64_t)a->v[i]+b->v[i]+carry;
        sum.v[i]=(uint32_t)n;carry=n>>32;
    }
    uint32_t borrow=subtract(&diff,&sum,&order);
    return carry || !borrow ? diff : sum;
}
static bool bit(const struct scalar *s,unsigned i) { return (s->v[i/32]>>(i%32))&1; }
static struct scalar multiply(const struct scalar *a,const struct scalar *b)
{
    struct scalar result={0},power=*a;
    for (unsigned i=0;i<256;++i) {
        if (bit(b,i)) { result=add(&result,&power); }
        power=add(&power,&power);
    }
    return result;
}
static struct scalar invert(const struct scalar *s)
{
    struct scalar e=order,result=one;e.v[0]-=2;
    for (unsigned i=256;i--;) {
        result=multiply(&result,&result);
        if (bit(&e,i)) { result=multiply(&result,s); }
    }
    return result;
}
bool ecdsa_p256_verify(const unsigned char key[64],const unsigned char hash[32],const unsigned char r[32],const unsigned char s[32])
{
    if (!hash || !p256_scalar_valid(r) || !p256_scalar_valid(s) || !p256_point_valid(key)) { return false; }
    struct scalar z=decode(hash),rr=decode(r),ss=decode(s);
    z=reduce(&z);
    struct scalar inverse=invert(&ss),u1=multiply(&z,&inverse),u2=multiply(&rr,&inverse);
    unsigned char scalar[32],a[64],b[64];
    encode(&u2,scalar);if (!p256_multiply(scalar,key,b)) { return false; }
    encode(&u1,scalar);
    unsigned any=0;
    for (unsigned i=0;i<32;++i) { any|=scalar[i]; }
    if (any) {
        p256_generator(a);
        if (!p256_multiply(scalar,a,a) || !p256_add(a,b,b)) { return false; }
    }
    struct scalar x=decode(b);x=reduce(&x);
    uint32_t different=0;
    for (unsigned i=0;i<8;++i) { different|=x.v[i]^rr.v[i]; }
    return different==0;
}

static unsigned der_scalar(unsigned char *out,const unsigned char value[32])
{
    unsigned first=0;
    while (first<31 && !value[first]) { ++first; }
    unsigned pad=value[first]>>7;
    out[0]=2;out[1]=(unsigned char)(32-first+pad);
    if (pad) { out[2]=0; }
    for (unsigned i=first;i<32;++i) { out[2+pad+i-first]=value[i]; }
    return (unsigned)out[1]+2;
}

size_t ecdsa_p256_sign(const unsigned char key[32],const unsigned char nonce[32],
                      const unsigned char hash[32],unsigned char der[72])
{
    if (!hash || !der || !p256_scalar_valid(key) || !p256_scalar_valid(nonce)) { return 0; }
    unsigned char point[64],r_bytes[32],s_bytes[32];
    p256_generator(point);
    if (!p256_multiply(nonce,point,point)) { return 0; }
    struct scalar r=decode(point),k=decode(nonce),d=decode(key),z=decode(hash);
    r=reduce(&r);z=reduce(&z);
    struct scalar rd=multiply(&r,&d),sum=add(&z,&rd),inverse=invert(&k),s=multiply(&inverse,&sum);
    encode(&r,r_bytes);encode(&s,s_bytes);
    size_t size=0;
    if (p256_scalar_valid(r_bytes) && p256_scalar_valid(s_bytes)) {
        der[0]=0x30;size=der_scalar(der+2,r_bytes);size+=der_scalar(der+2+size,s_bytes);
        der[1]=(unsigned char)size;size+=2;
    }
    crypto_wipe(&d,sizeof(d));crypto_wipe(&k,sizeof(k));crypto_wipe(&rd,sizeof(rd));
    crypto_wipe(&sum,sizeof(sum));crypto_wipe(&inverse,sizeof(inverse));crypto_wipe(&s,sizeof(s));
    crypto_wipe(s_bytes,sizeof(s_bytes));crypto_wipe(point,sizeof(point));return size;
}
