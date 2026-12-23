#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <netdb.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/select.h>
#include <unistd.h>

int main(void)
{
    _Static_assert(sizeof(uintptr_t) == 8 && CHAR_BIT == 8, "SDK integer ABI");
    char integer[32];
    if (snprintf(integer, sizeof(integer), "%" PRIu64, UINT64_C(4294967297)) != 10 || strcmp(integer, "4294967297")) {
        return 8;
    }
    struct in_addr v4;
    struct in6_addr v6;
    char text[INET6_ADDRSTRLEN];
    if (inet_pton(AF_INET, "192.0.2.1", &v4) != 1 || ntohl(v4.s_addr) != 0xc0000201 ||
        !inet_ntop(AF_INET, &v4, text, sizeof(text)) || strcmp(text, "192.0.2.1") ||
        inet_pton(AF_INET, "256.0.0.1", &v4) != 0 || inet_pton(AF_INET, "01.0.0.1", &v4) != 0 ||
        inet_pton(AF_INET6, "2001:db8::1", &v6) != 1 || !inet_ntop(AF_INET6, &v6, text, sizeof(text)) ||
        strcmp(text, "2001:db8::1") || inet_pton(AF_INET6, "::ffff:192.0.2.1", &v6) != 1 || v6.s6_addr[12] != 192 ||
        inet_pton(AF_INET6, "1::2::3", &v6) != 0 || inet_pton(AF_INET6, "", &v6) != 0) {
        return 1;
    }
    struct addrinfo hints = {.ai_family = AF_INET6, .ai_socktype = SOCK_STREAM, .ai_flags = AI_NUMERICHOST};
    struct addrinfo *list;
    if (getaddrinfo("::1", "443", &hints, &list) || !list || list->ai_next ||
        list->ai_addrlen != sizeof(struct sockaddr_in6) ||
        ntohs(((struct sockaddr_in6 *)list->ai_addr)->sin6_port) != 443) {
        return 2;
    }
    freeaddrinfo(list);
    if (getaddrinfo("::1", "65536", &hints, &list) != EAI_SERVICE || list) { return 3; }
    int fd = open("/boot/HELLO.ELF", O_RDONLY);
    if (fd < 0) { return 4; }
    struct pollfd rows[] = {{fd, POLLIN, 0}, {fd, POLLIN, 0}, {-1, POLLIN, 0}, {FD_SETSIZE, POLLIN, 0}};
    if (poll(rows, 4, 0) != 3 || rows[0].revents != POLLIN || rows[1].revents != POLLIN || rows[2].revents ||
        rows[3].revents != POLLNVAL) {
        return 5;
    }
    fd_set reads;
    FD_ZERO(&reads);
    FD_SET(fd, &reads);
    struct timeval timeout = {0};
    if (select(fd + 1, &reads, NULL, NULL, &timeout) != 1 || !FD_ISSET(fd, &reads) || close(fd) ||
        poll(rows, 1, 0) != 1 || rows[0].revents != POLLNVAL) {
        return 6;
    }
    struct timespec immediate = {0};
    if (ppoll(NULL, 0, &immediate, NULL) != 0) { return 7; }
    puts("PASS: POSIX numeric IPv4/IPv6 lookup and descriptor adapters.");
    return 0;
}
