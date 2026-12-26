#ifndef OS_NTP_CLIENT_H
#define OS_NTP_CLIENT_H
#include <stdbool.h>

/* Continuous NTP time sync (task 591): `ntp start IPv4 [PORT [POLL]]`. */
bool ntp_command(const char *line);
/* Called from the network worker service loop on the boot CPU. */
void ntp_client_service(void);
#endif
