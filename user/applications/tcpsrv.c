/* TCPSRV.ELF [port] [seconds]: a one-connection TCP echo server.
 * Listens on the port (default 7000), waits up to the given number of
 * seconds (default 30) for a client, echoes every byte until the client
 * closes its side, then closes and reports the byte count. Requires an
 * active TCP session. The http, https and tls modes serve one connection.
 * TLS credentials are a leaf-first concatenated DER chain and a P-256 scalar. */
#include "tcp_io.h"
#include "http_net.h"
#include "text_io.h"
#include "ecdsa.h"
#include "crypto.h"

static void number(uint64_t n)
{ char text[20];unsigned at=0;do { text[at++]=(char)('0'+n%10);n/=10; } while (n);while (at) { (void)uos_write(text+--at,1); } }
static unsigned parse(const char *p,unsigned fallback,unsigned limit)
{
    unsigned n=0;
    if (!*p) { return fallback; }
    for (;*p;++p) {
        if (*p<'0' || *p>'9' || n>limit/10) { return 0; }
        n=n*10+(unsigned)(*p-'0');
    }
    return n<=limit ? n : 0;
}
static int failed(const char *what,int64_t result)
{
    uos_puts("tcpsrv: ");uos_puts(what);uos_puts(" failed: ");
    uos_puts(result==UOS_ENETDOWN ? "no active TCP network session" : result==UOS_EBUSY ? "port in use" :
             result==UOS_ETIMEDOUT ? "timed out" : result==UOS_ECONNRESET ? "connection reset" :
             result==UOS_EACCES ? "network permission removed" : "error");
    uos_puts("\n");return 1;
}
static bool copy_file(struct http1_io *io,uint64_t fd,uint64_t bytes)
{
    unsigned char stream[512];
    while (bytes) {
        size_t n=bytes>sizeof(stream) ? sizeof(stream) : (size_t)bytes;
        if (uos_read(fd,stream,n)!=(int64_t)n || !http1_chunk(io,stream,n)) { return false; }
        bytes-=n;
    }
    return http1_chunk(io,NULL,0);
}
static bool write_text(struct http1_io *io,const char *data)
{ return io->write(io->context,data,uos_length(data)); }
static bool serve_http(struct http_net *net,bool data_root)
{
    struct http1_io io=http_net_io(net);
    for (unsigned i=0;i<8;++i) {
        struct http1_message request;
        int status=http1_headers(&io,&request,true);
        if (status<=0) { return !status && i>0; }
        int64_t fd=uos_call(UOS_SYS_VFS_CONTROL,UOS_VFS_OPEN_BENEATH,(uintptr_t)request.path,
                             uos_length(request.path),data_root,0,0);
        struct uos_file_info info;
        bool present=fd>=0 && !uos_fstat((uint64_t)fd,&info) && info.bytes<=HTTP1_BODY_MAX;
        bool close=request.close || i==7;
        bool ok=write_text(&io,present ?
            "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nTransfer-Encoding: chunked\r\n" :
            "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n") &&
            write_text(&io,close ? "Connection: close\r\n\r\n" : "Connection: keep-alive\r\n\r\n");
        if (present && ok) { ok=copy_file(&io,(uint64_t)fd,info.bytes); }
        if (fd>=0 && uos_close((uint64_t)fd)) { ok=false; }
        if (!ok || close) { return ok; }
    }
    return true;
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
static bool serve(uint64_t client,int64_t limit,bool http,bool secure,bool data_root,unsigned cert_arg)
{
    struct tls_net tcp={.socket=client,.deadline=limit};
    struct tls13_channel channel;
    struct http_net net={&tcp,secure ? &channel : NULL};
    if (secure) {
        char cert_path[256],key_path[256];
        unsigned char certificate[TLS13_TRANSCRIPT_MAX],key[32]={0};
        struct tls13_certificate chain[TLS13_CERT_CHAIN_MAX];
        size_t cert_bytes,key_bytes,count=0;
        bool good=uos_arg(cert_arg,cert_path,sizeof(cert_path))>0 && uos_arg(cert_arg+1,key_path,sizeof(key_path))>0 &&
            tls_file(cert_path,certificate,sizeof(certificate),&cert_bytes) &&
            (count=certificate_chain(certificate,cert_bytes,chain))!=0 &&
            tls_file(key_path,key,sizeof(key),&key_bytes) && key_bytes==sizeof(key);
        if (good) {
            struct tls13_identity identity={chain,count,server_sign,key};
            struct tls13_io io=tls_net_io(&tcp);
            enum tls13_client_result result=tls13_accept(&channel,&io,&identity);
            good=result==TLS13_CLIENT_OK;
            if (!good) { uos_puts("TLS handshake result=");number((unsigned)result);uos_puts("\n"); }
        }
        crypto_wipe(key,sizeof(key));
        if (!good) { return false; }
    }
    bool ok;
    if (http) { ok=serve_http(&net,data_root); }
    else {
        unsigned char message[512];
        int64_t n=tls13_read(&channel,message,sizeof(message));
        ok=n>0 && tls13_write(&channel,message,(size_t)n);
    }
    if (secure && !tls13_close(&channel)) { ok=false; }
    return ok;
}

int app_main(void)
{
    char text[16]={0};
    if (uos_argc()>1 && uos_arg(1,text,sizeof(text))<0) { return 2; }
    bool http=text_equal(text,"http") || text_equal(text,"https");
    bool secure=text_equal(text,"tls") || text_equal(text,"https");
    bool data_root=false;
    unsigned cert_arg=http ? 4 : 3;
    unsigned seconds=30;
    if (http || secure) {
        unsigned expected=secure ? cert_arg+2 : 4;
        char root[8];
        if (uos_argc()!=expected || uos_arg(2,text,sizeof(text))<=0 ||
            (http && (uos_arg(3,root,sizeof(root))<=0 || (!text_equal(root,"/boot") && !text_equal(root,"/data"))))) {
            uos_puts("Usage: tcpsrv tls PORT CERT.DER KEY.BIN | http PORT ROOT | https PORT ROOT CERT.DER KEY.BIN\n");
            return 2;
        }
        data_root=http && text_equal(root,"/data");seconds=75;
    }
    unsigned port=parse(text,7000,65535);
    if (!http && !secure) {
        text[0]=0;
        if (uos_argc()>2 && uos_arg(2,text,sizeof(text))<0) { return 2; }
        seconds=parse(text,30,300);
    }
    if (!port || !seconds) { uos_puts("Usage: tcpsrv [port 1..65535] [seconds 1..300]\n");return 2; }
    int64_t listener=uos_tcp_listen((uint16_t)port);
    if (listener<0) { return failed("listen",listener); }
    uos_puts("tcpsrv: listening on port ");number(port);uos_puts("\n");
    int64_t limit=uos_time_ms()+(int64_t)seconds*1000;
    int64_t client=UOS_EAGAIN;
    while (client==UOS_EAGAIN) {
        int64_t wait=limit-uos_time_ms();
        if (wait<=0) { (void)uos_tcp_close((uint64_t)listener);return failed("accept",UOS_ETIMEDOUT); }
        int64_t ready=uos_socket_wait(UOS_EVENT_TCP,(uint64_t)listener,UOS_EVENT_READ,
                                      (unsigned)(wait>UOS_WAIT_MAX_MS ? UOS_WAIT_MAX_MS : wait));
        if (ready<0) { (void)uos_tcp_close((uint64_t)listener);return failed("wait",ready); }
        client=uos_tcp_accept((uint64_t)listener);
    }
    /* One client per run: stop listening so later connections are refused. */
    (void)uos_tcp_close((uint64_t)listener);
    if (client<0) { return failed("accept",client); }
    uos_puts("tcpsrv: client connected\n");
    if (http || secure) {
        bool ok=serve((uint64_t)client,limit,http,secure,data_root,cert_arg);
        (void)uos_tcp_shutdown_write((uint64_t)client);
        (void)uos_socket_wait(UOS_EVENT_TCP,(uint64_t)client,UOS_EVENT_FIN_ACK,2000);
        (void)uos_tcp_close((uint64_t)client);
        uos_puts(ok ? "PASS: tcpsrv served the connection.\n" : "tcpsrv: connection rejected.\n");
        return ok ? 0 : 1;
    }
    unsigned char buffer[UOS_TCP_MAX_BYTES];uint64_t total=0;
    for (;;) {
        int64_t n=tcp_read_until((uint64_t)client,buffer,sizeof(buffer),limit);
        if (n==0) { break; }
        if (n<0) { (void)uos_tcp_close((uint64_t)client);return failed("read",n); }
        int64_t w=tcp_write_all((uint64_t)client,buffer,(size_t)n,limit);
        if (w) { (void)uos_tcp_close((uint64_t)client);return failed("write",w); }
        total+=(uint64_t)n;
    }
    (void)uos_tcp_shutdown_write((uint64_t)client);
    (void)uos_socket_wait(UOS_EVENT_TCP,(uint64_t)client,UOS_EVENT_FIN_ACK,2000);
    (void)uos_tcp_close((uint64_t)client);
    uos_puts("PASS: tcpsrv echoed ");number(total);uos_puts(" bytes and closed.\n");
    return 0;
}
