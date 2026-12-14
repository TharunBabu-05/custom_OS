#include "user.h"

/* Run as the last stage of a pipeline with a single 'p' byte on stdin. */
int app_main(void)
{
    const struct uos_tcp_peer loopback={.ipv4={127,0,0,1},.port=7142};
    int listener=(int)uos_nfd_tcp_listen(loopback.port);
    int client=(int)uos_nfd_tcp_open(&loopback);
    if (listener<0 || client<0) { return 1; }
    struct uos_poll_fd row={.fd=listener,.events=UOS_EVENT_READ};
    if (uos_poll(&row,1,1500)!=1 || !(row.revents&UOS_EVENT_READ)) { return 2; }
    int server=(int)uos_nfd_tcp_accept((unsigned)listener);
    row=(struct uos_poll_fd){.fd=client,.events=UOS_EVENT_WRITE};
    if (server<0 || uos_poll(&row,1,1500)!=1 || !(row.revents&UOS_EVENT_WRITE) ||
        uos_nfd_write((unsigned)client,"s",1)!=1) { return 3; }

    struct uos_poll_fd mixed[]={{.fd=0,.events=UOS_EVENT_READ},{.fd=server,.events=UOS_EVENT_READ}};
    unsigned seen=0;
    for (unsigned attempt=0;attempt<8 && seen!=3;++attempt) {
        if (uos_poll(mixed,2,1500)<=0) { return 4; }
        for (unsigned i=0;i<2;++i) {
            if (mixed[i].fd<0 || !(mixed[i].revents&UOS_EVENT_READ)) { continue; }
            char byte;
            if (uos_nfd_read((unsigned)mixed[i].fd,&byte,1)!=1 || byte!=(i ? 's' : 'p')) { return 5; }
            mixed[i].fd=-1;seen|=1u<<i;
        }
        if (mixed[0].fd>=0 && (mixed[0].revents&UOS_EVENT_ERROR)) { return 6; }
        if (mixed[1].fd>=0 && (mixed[1].revents&(UOS_EVENT_HANGUP|UOS_EVENT_ERROR))) { return 6; }
    }
    if (seen!=3) { return 6; }
    row=(struct uos_poll_fd){.fd=server,.events=UOS_EVENT_READ};
    if (uos_poll(&row,1,15)!=0 || row.revents) { return 7; }
    if (uos_nfd_close((unsigned)server) || uos_poll(&row,1,0)!=1 ||
        !(row.revents&(UOS_EVENT_ERROR|UOS_EVENT_HANGUP))) { return 8; }
    int replacement=(int)uos_nfd_tcp_accept((unsigned)listener);
    if (replacement!=UOS_EAGAIN || uos_nfd_close((unsigned)client) ||
        uos_nfd_close((unsigned)listener)) { return 9; }
    int reused=(int)uos_nfd_tcp_listen(loopback.port+1);
    row=(struct uos_poll_fd){.fd=reused,.events=UOS_EVENT_READ};
    if (reused!=listener || uos_poll(&row,1,15)!=0 || row.revents ||
        uos_nfd_close((unsigned)reused)) { return 10; }
    uos_puts("PASS: mixed pipe and TCP poll, timeout and closed descriptor.\n");
    return 0;
}
