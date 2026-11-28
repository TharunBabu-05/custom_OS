/* TCPSRV.ELF [port] [seconds]: a one-connection TCP echo server.
 * Listens on the port (default 7000), waits up to the given number of
 * seconds (default 30) for a client, echoes every byte until the client
 * closes its side, then closes and reports the byte count. Requires an
 * active wired or Wi-Fi TCP session (ethtcpup, ethdhcp up or netup). */
#include "tcp_io.h"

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

int app_main(void)
{
    char text[16]={0};
    if (uos_argc()>1 && uos_arg(1,text,sizeof(text))<0) { return 2; }
    unsigned port=parse(text,7000,65535);
    text[0]=0;
    if (uos_argc()>2 && uos_arg(2,text,sizeof(text))<0) { return 2; }
    unsigned seconds=parse(text,30,300);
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
