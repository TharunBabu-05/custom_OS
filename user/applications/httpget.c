#include "http_net.h"
#include "text_io.h"
#include <string.h>

static unsigned char anchors[TLS13_BUNDLE_MAX],record[TLS13_LARGE_RECORD_BYTES];
static struct tls13_session session;

static bool output(void *context,const void *data,size_t bytes)
{ (void)context;return text_write(data,bytes); }

int app_main(void)
{
    char address[16],port[6],host[254],path[HTTP1_PATH_MAX],count_arg[4],root_path[256];
    char alternate_host[270]={0};
    const char *alternate_address=NULL;
    int64_t argc=uos_argc();
    unsigned count=1;
    if (argc<5 || argc>8 || uos_arg(1,address,sizeof(address))<=0 || uos_arg(2,port,sizeof(port))<=0 ||
        uos_arg(3,host,sizeof(host))<=0 || uos_arg(4,path,sizeof(path))<=0 ||
        (argc>=6 && (uos_arg(5,count_arg,sizeof(count_arg))<=0 || !text_count(count_arg,8,&count) || !count))) {
        uos_puts("Usage: httpget ADDRESS PORT HOST PATH [COUNT [ROOT.DER|system [REDIRECT_HOST=ADDRESS]]]\n");return 2;
    }
    struct uos_tcp_peer peer;
    if (!tls_net_peer(address,port,&peer)) { return 2; }
    bool secure=argc>=7;
    if (argc==8) {
        if (uos_arg(7,alternate_host,sizeof(alternate_host))<=0) { return 2; }
        char *separator=alternate_host;
        while (*separator && *separator!='=') { ++separator; }
        if (separator==alternate_host || !*separator || !separator[1]) { return 2; }
        *separator=0;alternate_address=separator+1;
    }
    struct tls13_certificate root[TLS13_CERT_CHAIN_MAX];
    struct tls13_roots roots={.anchors=root};
    struct uos_utc_time time;
    if (secure) {
        if (uos_arg(6,root_path,sizeof(root_path))<=0 || uos_utc_time(&time)) {
            uos_puts("HTTPS requires a readable root certificate and kernel UTC.\n");return 1;
        }
        roots.now=time.unix_seconds;
        size_t bytes;
        bool system=text_equal(root_path,"system");
        if (tls_file(system ? TLS13_BUNDLE_PATH : root_path,anchors,
            system ? sizeof(anchors) : PINNED_CERT_MAX,&bytes)) {
            if (system) { roots.count=x509_read_bundle(anchors,bytes,roots.now,root); }
            else { root[0]=(struct tls13_certificate){anchors,bytes};roots.count=1; }
        }
        if (!roots.count) { uos_puts("HTTPS root trust unavailable.\n");return 1; }
    }
    char origin[254];memcpy(origin,host,uos_length(host)+1);
    struct tls_net tcp={0};
    struct tls13_channel tls;
    struct http_net net={&tcp,secure ? &tls : NULL};
    struct http1_io io;
    unsigned redirects=0,done=0;
    bool good=true;
    int64_t deadline=uos_time_ms()+75000;
connect:
    if (uos_time_ms()>=deadline) { uos_puts("httpget: request deadline reached.\n");return 1; }
    if (!tls_net_open(&tcp,&peer)) { uos_puts("httpget: TCP connect failed.\n");return 1; }
    tcp.deadline=deadline;
    if (secure) {
        enum tls13_auth_result auth=TLS13_AUTH_FORMAT;
        struct tls13_io transport=tls_net_io(&tcp);
        if (uos_utc_time(&time)) { tls_net_close(&tcp);return 1; }
        roots.now=time.unix_seconds;
        if (tls13_connect_http_cached(&tls,&transport,host,peer.port,&roots,&session,&auth)!=TLS13_CLIENT_OK) {
            tls_net_close(&tcp);
            uos_puts(auth==TLS13_AUTH_NAME ? "HTTPS certificate hostname rejected.\n" : "HTTPS handshake failed.\n");
            return 1;
        }
        tls13_receive_buffer(&tls,record);
    }
    io=http_net_io(&net);
    while (done<count && good) {
        struct http1_message reply;
        good=http1_get(&io,host,path,done+1==count) && http1_headers(&io,&reply,false)==1;
        if (!good) { break; }
        if (reply.status!=200) {
            char next_host[254],target[HTTP1_PATH_MAX];
            unsigned next_port;
            good=secure && redirects<HTTP1_REDIRECT_MAX &&
                http1_redirect(&reply,host,peer.port,next_host,&next_port,target);
            if (!good) { break; }
            const char *destination=text_equal(next_host,origin) ? address :
                text_equal(next_host,alternate_host) ? alternate_address : NULL;
            if (!destination) { good=false;break; }
            unsigned value=next_port;
            size_t at=sizeof(port)-1;
            port[at]=0;
            do { port[--at]=(char)('0'+value%10);value/=10; } while (value);
            memmove(port,port+at,sizeof(port)-at);
            if (!tls_net_peer(destination,port,&peer)) { good=false;break; }
            ++redirects;memcpy(host,next_host,uos_length(next_host)+1);memcpy(path,target,uos_length(target)+1);
            (void)tls13_close(&tls);tls_net_close(&tcp);
            goto connect;
        }
        ++done;
        good=http1_body(&io,&reply,output,NULL);
        if (good && reply.close && done<count) {
            if (secure && !tls13_close(&tls)) { good=false;break; }
            tls_net_close(&tcp);
            goto connect;
        }
    }
    if (secure && !tls13_close(&tls)) { good=false; }
    tls_net_close(&tcp);
    if (!good) { uos_puts("httpget: response incomplete or rejected.\n"); }
    return good ? 0 : 1;
}
