#include "http_net.h"
#include "text_io.h"

static bool output(void *context,const void *data,size_t bytes)
{ (void)context;return text_write(data,bytes); }

int app_main(void)
{
    char address[16],port[6],host[254],path[HTTP1_PATH_MAX],count_arg[4],root_path[256];
    int64_t argc=uos_argc();
    unsigned count=1;
    if (argc<5 || argc>7 || uos_arg(1,address,sizeof(address))<=0 || uos_arg(2,port,sizeof(port))<=0 ||
        uos_arg(3,host,sizeof(host))<=0 || uos_arg(4,path,sizeof(path))<=0 ||
        (argc>=6 && (uos_arg(5,count_arg,sizeof(count_arg))<=0 || !text_count(count_arg,8,&count) || !count))) {
        uos_puts("Usage: httpget ADDRESS PORT HOST PATH [COUNT [ROOT.DER]]\n");return 2;
    }
    struct uos_tcp_peer peer;
    if (!tls_net_peer(address,port,&peer)) { return 2; }
    bool secure=argc==7;
    unsigned char anchor[PINNED_CERT_MAX];
    struct tls13_certificate root={.der=anchor};
    struct uos_utc_time time;
    if (secure && (uos_arg(6,root_path,sizeof(root_path))<=0 ||
        !tls_file(root_path,anchor,sizeof(anchor),&root.bytes) || uos_utc_time(&time))) {
        uos_puts("HTTPS requires a readable root certificate and kernel UTC.\n");return 1;
    }
    struct tls_net tcp={0};
    if (!tls_net_open(&tcp,&peer)) { uos_puts("httpget: TCP connect failed.\n");return 1; }
    struct tls13_channel tls;
    if (secure) {
        struct tls13_roots roots={&root,1,time.unix_seconds};
        enum tls13_auth_result auth=TLS13_AUTH_FORMAT;
        struct tls13_io io=tls_net_io(&tcp);
        if (tls13_connect(&tls,&io,host,NULL,NULL,&roots,&auth)!=TLS13_CLIENT_OK) {
            tls_net_close(&tcp);
            uos_puts(auth==TLS13_AUTH_NAME ? "HTTPS certificate hostname rejected.\n" : "HTTPS handshake failed.\n");
            return 1;
        }
    }
    struct http_net net={&tcp,secure ? &tls : NULL};
    struct http1_io io=http_net_io(&net);
    bool good=true;
    for (unsigned i=0;i<count && good;++i) {
        struct http1_message reply;
        good=http1_get(&io,host,path,i+1==count) && http1_headers(&io,&reply,false)==1 && reply.status==200 &&
            (!reply.close || i+1==count) && http1_body(&io,&reply,output,NULL);
    }
    if (secure && !tls13_close(&tls)) { good=false; }
    tls_net_close(&tcp);
    if (!good) { uos_puts("httpget: response incomplete or rejected.\n"); }
    return good ? 0 : 1;
}
