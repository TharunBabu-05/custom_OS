#include "user.h"
#include "tcp_io.h"

static int64_t wait_fd(int fd,unsigned events,unsigned ms)
{
    struct uos_poll_fd rows[]={{.fd=fd,.events=(uint16_t)events},
                              {.fd=-1,.events=UOS_EVENT_WRITE}};
    int64_t ready=uos_poll(rows,2,ms);
    return rows[1].revents ? UOS_ERROR : ready>0 ? rows[0].revents : ready;
}

int app_main(void)
{
    if (uos_argc()==2) {
        char port[6];
        if (uos_arg(1,port,sizeof(port))<=0) { return 7; }
        unsigned n=0;
        for (unsigned i=0;port[i];++i) {
            if (port[i]<'0' || port[i]>'9') { return 7; }
            n=n*10+(unsigned)(port[i]-'0');
        }
        if (!n || n>65535) { return 7; }
        struct uos_tcp_peer remote={.ipv4={192,0,2,1},.port=(uint16_t)n};
        int64_t socket=uos_tcp_open(&remote);
        if (socket<0) { return 8; }
        int64_t error=tcp_wait_connected((uint64_t)socket,uos_time_ms()+4000);
        if (uos_tcp_close((uint64_t)socket) || (error!=UOS_ECONNRESET && error!=UOS_ETIMEDOUT)) { return 9; }
        uos_puts("PASS: RV64 TCP connect failed on a closed port and the socket closed.\n");
        return 0;
    }
    static const struct uos_tcp_peer peer={.ipv4={127,0,0,1},.port=7040};
    int listener=(int)uos_nfd_tcp_listen(peer.port);
    if (listener<0 || wait_fd(listener,UOS_EVENT_READ,15)!=0) { return 1; }
    int client=(int)uos_nfd_tcp_open(&peer);
    if (client<0 || wait_fd(client,UOS_EVENT_WRITE,1500)!=UOS_EVENT_WRITE ||
        wait_fd(listener,UOS_EVENT_READ,1500)!=UOS_EVENT_READ) { return 2; }
    int server=(int)uos_nfd_tcp_accept((unsigned)listener);
    if (server<0 || uos_nfd_close((unsigned)listener) ||
        uos_nfd_write((unsigned)client,"oak",3)!=3 || uos_nfd_tcp_shutdown_write((unsigned)client)) { return 3; }
    char buf[3];
    if (wait_fd(server,UOS_EVENT_READ,1500)!=UOS_EVENT_READ ||
        uos_nfd_read((unsigned)server,buf,2)!=2 || buf[0]!='o' || buf[1]!='a' ||
        uos_nfd_read((unsigned)server,buf,2)!=1 || buf[0]!='k' ||
        wait_fd(server,UOS_EVENT_READ,1500)!=UOS_EVENT_READ ||
        uos_nfd_read((unsigned)server,buf,2)!=0) { return 4; }
    if (uos_nfd_write((unsigned)server,"yes",3)!=3 || uos_nfd_tcp_shutdown_write((unsigned)server) ||
        wait_fd(client,UOS_EVENT_READ,1500)!=UOS_EVENT_READ ||
        uos_nfd_read((unsigned)client,buf,sizeof(buf))!=3 || buf[0]!='y' || buf[1]!='e' || buf[2]!='s' ||
        wait_fd(client,UOS_EVENT_READ,1500)!=UOS_EVENT_READ ||
        uos_nfd_read((unsigned)client,buf,1)!=0) { return 5; }
    if (uos_nfd_close((unsigned)server) || uos_nfd_close((unsigned)client) ||
        uos_nfd_read((unsigned)client,buf,1)!=UOS_EBADF) { return 6; }
    uos_puts("PASS: RV64 TCP loopback, numbered readiness, short read, half-close and cleanup.\n");
    return 0;
}
