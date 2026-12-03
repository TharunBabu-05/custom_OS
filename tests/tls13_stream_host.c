#include "tls13_client.h"
#include "ecdsa.h"
#include "crypto.h"
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#include <bcrypt.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static bool from_peer(void *unused,void *data,size_t count)
{ (void)unused;return fread(data,1,count,stdin)==count; }
static bool to_peer(void *unused,const void *data,size_t count)
{ (void)unused;return fwrite(data,1,count,stdout)==count && !fflush(stdout); }
static bool random_bytes(void *unused,void *data,size_t count)
{ (void)unused;return BCryptGenRandom(NULL,data,(ULONG)count,BCRYPT_USE_SYSTEM_PREFERRED_RNG)==0; }
static bool sign_hash(void *key,const unsigned char hash[32],unsigned char der[72],size_t *bytes)
{
    unsigned char nonce[32];
    *bytes=0;
    for (unsigned i=0;i<4 && !*bytes;++i) {
        if (!random_bytes(NULL,nonce,sizeof(nonce))) { break; }
        *bytes=ecdsa_p256_sign(key,nonce,hash,der);
    }
    crypto_wipe(nonce,sizeof(nonce));return *bytes!=0;
}
static size_t load(const char *path,unsigned char *buffer,size_t capacity)
{
    FILE *file=fopen(path,"rb");
    if (!file) { return 0; }
    size_t bytes=fread(buffer,1,capacity,file);
    bool good=fgetc(file)==EOF && !ferror(file);
    fclose(file);return good ? bytes : 0;
}
int main(int argc,char **argv)
{
    if (_setmode(_fileno(stdin),_O_BINARY)<0 || _setmode(_fileno(stdout),_O_BINARY)<0) { return 2; }
    const struct tls13_io io={NULL,from_peer,to_peer,random_bytes};
    struct tls13_channel channel;
    enum tls13_client_result result;
    unsigned char cert[PINNED_CERT_MAX],intermediate[PINNED_CERT_MAX];
    bool server=argc==5 && !strcmp(argv[1],"server");
    if (server) {
        struct tls13_certificate chain[]={{cert,load(argv[2],cert,sizeof(cert))},
            {intermediate,load(argv[3],intermediate,sizeof(intermediate))}};
        unsigned char key[32];
        if (!chain[0].bytes || !chain[1].bytes || load(argv[4],key,sizeof(key))!=sizeof(key)) { return 2; }
        const struct tls13_identity identity={chain,2,sign_hash,key};
        result=tls13_accept(&channel,&io,&identity);
        crypto_wipe(key,sizeof(key));
    } else if (argc==4 && !strcmp(argv[1],"client")) {
        struct tls13_certificate root={cert,load(argv[2],cert,sizeof(cert))};
        if (!root.bytes) { return 2; }
        const struct tls13_roots roots={&root,1,(uint64_t)time(NULL)};
        enum tls13_auth_result auth;
        result=tls13_connect(&channel,&io,argv[3],NULL,NULL,&roots,&auth);
    } else { return 2; }
    if (result!=TLS13_CLIENT_OK) { fprintf(stderr,"TLS handshake result=%u\n",(unsigned)result);return 3; }
    static const char request[]="interop TLS check";
    char reply[sizeof(request)];
    size_t offset=0;
    if (!server && !tls13_write(&channel,request,sizeof(request))) { return 4; }
    while (offset<sizeof(reply)) {
        int64_t n=tls13_read(&channel,reply+offset,sizeof(reply)-offset);
        if (n<=0) { return 5; }
        offset+=(size_t)n;
    }
    if (memcmp(reply,request,sizeof(request)) || (server && !tls13_write(&channel,reply,sizeof(reply)))) { return 6; }
    return tls13_close(&channel) ? 0 : 7;
}
