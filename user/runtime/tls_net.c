#include "tls_net.h"
#include "tcp_io.h"
#include "ecdsa.h"
#include "crypto.h"
#include <string.h>

static unsigned decimal(const char **at,unsigned limit)
{
    const char *p=*at;
    if (*p<'0' || *p>'9') { return limit+1; }
    unsigned n=0;
    while (*p>='0' && *p<='9') {
        unsigned digit=(unsigned)(*p++-'0');
        if (n>(limit-digit)/10) { return limit+1; }
        n=10*n+digit;
    }
    *at=p;
    return n;
}

bool tls_net_peer(const char *address,const char *port,struct uos_tcp_peer *peer)
{
    for (unsigned i=0;i<4;++i) {
        unsigned octet=decimal(&address,255);
        if (octet>255 || *address!=(i==3 ? 0 : '.')) { return false; }
        peer->ipv4[i]=(uint8_t)octet;
        ++address;
    }
    unsigned number=decimal(&port,65535);
    if (!number || number>65535 || *port) { return false; }
    peer->port=(uint16_t)number;
    peer->reserved=0;
    return true;
}

static bool read_exact(void *context,void *data,size_t bytes)
{
    struct tls_net *net=context;
    net->error=tcp_read_exact(net->socket,data,bytes,net->deadline);
    return !net->error;
}

static bool write_all(void *context,const void *data,size_t bytes)
{
    struct tls_net *net=context;
    net->error=tcp_write_all(net->socket,data,bytes,net->deadline);
    return !net->error;
}

static bool fresh_random(void *context,void *out,size_t bytes)
{ (void)context;return uos_random(out,bytes)==0; }

bool tls_net_check_pin(const struct pinned_cert *cert,void *context)
{
    int64_t *policy=context;
    *policy=uos_trust_check(cert->digest,cert->not_before,cert->not_after);
    return *policy==0;
}


bool tls_net_open(struct tls_net *net,const struct uos_tcp_peer *peer)
{
    int64_t socket=uos_tcp_open(peer);
    net->error=socket;
    if (socket<=0) { return false; }
    net->socket=(uint64_t)socket;
    net->deadline=uos_time_ms()+75000;
    net->error=tcp_wait_connected(net->socket,uos_time_ms()+8000);
    if (net->error) { tls_net_close(net); }
    return !net->error;
}

struct tls13_io tls_net_io(struct tls_net *net)
{ return (struct tls13_io){net,read_exact,write_all,fresh_random}; }

void tls_net_close(struct tls_net *net)
{ if (net->socket) { (void)uos_tcp_close(net->socket);net->socket=0; } }

bool tls_file(const char *path,void *out,size_t capacity,size_t *bytes)
{
    int64_t fd=uos_open(path,UOS_READ);
    if (fd<0) { return false; }
    struct uos_file_info info;
    bool ok=!uos_fstat((uint64_t)fd,&info) && info.bytes && info.bytes<=capacity;
    size_t at=0;
    while (ok && at<info.bytes) {
        size_t count=info.bytes-at;
        if (count>512) { count=512; }
        if (uos_read((uint64_t)fd,(unsigned char *)out+at,count)!=(int64_t)count) { ok=false; }
        at+=count;
    }
    if (uos_close((uint64_t)fd)) { ok=false; }
    if (ok) { *bytes=at; }
    return ok;
}

int tls_net_failure(enum tls13_client_result result,enum tls13_auth_result auth,int64_t policy,int64_t network)
{
    if (result==TLS13_CLIENT_RANDOM) { uos_puts("TLS needs hardware randomness. Run rngtest in the monitor.\n"); }
    else if (result==TLS13_CLIENT_AUTH) {
        if (auth==TLS13_AUTH_NAME) { uos_puts("TLS peer DNS name rejected.\n"); }
        else if (policy==UOS_ENOENT) { uos_puts("TLS peer certificate fingerprint is not enrolled.\n"); }
        else if (policy==UOS_ECERTTIME) { uos_puts("TLS peer certificate is outside its UTC validity window.\n"); }
        else if (policy==UOS_ENOTIME) { uos_puts("TLS certificate trust requires UTC.\n"); }
        else { uos_puts("TLS server authentication rejected.\n"); }
    } else if (result==TLS13_CLIENT_HELLO || result==TLS13_CLIENT_RECORD) {
        uos_puts("TLS record or negotiation rejected.\n");
    } else if (result==TLS13_CLIENT_ECHO) { uos_puts("TLS encrypted echo did not match.\n"); }
    else if (result==TLS13_CLIENT_RESPONSE) { uos_puts("HTTPS response format, size, or completeness rejected.\n"); }
    else if (result==TLS13_CLIENT_ARGUMENT) { uos_puts("TLS DNS name rejected.\n"); }
    else if (network==UOS_ENETDOWN) { uos_puts("TLS needs an active TCP network session.\n"); }
    else if (network==UOS_EHOSTUNREACH) { uos_puts("TLS peer did not answer ARP or is off-subnet.\n"); }
    else if (network==UOS_ECONNRESET) { uos_puts("TLS TCP connection was refused or reset.\n"); }
    else if (network==UOS_ETIMEDOUT) { uos_puts("TLS TCP exchange timed out.\n"); }
    else if (network==UOS_EINTR) { uos_puts("TLS TCP exchange interrupted.\n"); }
    else { uos_puts("TLS TCP exchange ended early.\n"); }
    return 1;
}

static bool server_sign(void *key,const unsigned char hash[32],unsigned char der[72],size_t *n)
{
    unsigned char nonce[32];
    size_t bytes=0;
    for (unsigned i=0;i<4 && !bytes;++i) {
        if (uos_random(nonce,sizeof(nonce))) { break; }
        bytes=ecdsa_p256_sign(key,nonce,hash,der);
    }
    crypto_wipe(nonce,sizeof(nonce));
    *n=bytes;return bytes!=0;
}
static bool keyring_sign_tls(void *handle,const unsigned char hash[32],unsigned char der[72],size_t *n)
{
    int64_t result=uos_key_sign(*(const uint64_t *)handle,hash,der);
    *n=result>0?(size_t)result:0;
    return *n!=0;
}
static size_t certificate_chain(const unsigned char *data,size_t bytes,struct tls13_certificate *chain)
{
    size_t count=0;
    while (bytes) {
        if (bytes<2 || data[0]!=0x30 || count==TLS13_CERT_CHAIN_MAX) { return 0; }
        size_t header=2,body=data[1];
        if (body>=128) {
            size_t length_bytes=body&127;
            if (!length_bytes || length_bytes>2 || length_bytes>bytes-header || !data[2]) { return 0; }
            body=0;
            for (size_t i=0;i<length_bytes;++i) { body=(body<<8)|data[header++]; }
            if (body<128) { return 0; }
        }
        if (body>bytes-header || header+body>PINNED_CERT_MAX) { return 0; }
        size_t size=header+body;
        chain[count++]=(struct tls13_certificate){data,size};
        data+=size;bytes-=size;
    }
    return count;
}
bool tls_net_identity_load(struct tls_net_server *server,const char *certificate,const char *private_key)
{
    size_t chain_bytes,key_bytes,count;
    if (!tls_file(certificate,server->der,sizeof(server->der),&chain_bytes) ||
        !(count=certificate_chain(server->der,chain_bytes,server->chain))) { return false; }
    if (*private_key=='@') {
        unsigned char public[64];
        int64_t key=uos_key_find(private_key+1);
        if (key<=0 || uos_key_public((uint64_t)key,public)) { return false; }
        server->key_handle=(uint64_t)key;
        server->identity=(struct tls13_identity){server->chain,count,keyring_sign_tls,&server->key_handle};
        return true;
    }
    if (!tls_file(private_key,server->key,sizeof(server->key),&key_bytes) || key_bytes!=sizeof(server->key)) {
        crypto_wipe(server->key,sizeof(server->key));
        return false;
    }
    server->identity=(struct tls13_identity){server->chain,count,server_sign,server->key};
    return true;
}
bool tls_net_identity_bundle(struct tls_net_server *server,const char *file)
{
    uint8_t material[TLS13_TRANSCRIPT_MAX+32];
    size_t length=0,count=0;
    if (tls_file(file,material,sizeof(material),&length) && length>sizeof(server->key)) {
        length-=sizeof(server->key);
        memcpy(server->der,material,length);
        count=certificate_chain(server->der,length,server->chain);
        if (count) { memcpy(server->key,material+length,sizeof(server->key)); }
    }
    crypto_wipe(material,sizeof(material));
    if (!count) { return false; }
    server->identity=(struct tls13_identity){server->chain,count,server_sign,server->key};
    return true;
}
