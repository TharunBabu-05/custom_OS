#include "user.h"

int app_main(void)
{
    int64_t listener = uos_nfd_tcp_listen(7143);
    if (listener < 0) { return 1; }
    if (uos_write("r", 1) != 1) { return 1; }
    struct uos_poll_fd row = {.fd = (int)listener, .events = UOS_EVENT_READ};
    if (uos_poll(&row, 1, 10000) != 1 || !(row.revents & UOS_EVENT_READ)) { return 2; }
    int64_t peer = uos_nfd_tcp_accept((unsigned)listener);
    if (peer < 0 || uos_nfd_write((unsigned)peer, "wasmnet\n", 8) != 8 || uos_nfd_tcp_shutdown_write((unsigned)peer)) {
        return 3;
    }
    row = (struct uos_poll_fd){.fd = (int)peer, .events = UOS_EVENT_READ};
    char byte;
    if (uos_poll(&row, 1, 10000) != 1 || uos_nfd_read((unsigned)peer, &byte, 1) != 0) { return 4; }
    return uos_nfd_close((unsigned)peer) || uos_nfd_close((unsigned)listener) ? 5 : 0;
}
