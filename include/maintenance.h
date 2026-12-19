#ifndef OUROS_MAINTENANCE_H
#define OUROS_MAINTENANCE_H
#include <stdbool.h>
#include <stdint.h>
bool maintenance_command(const char *);
void maintenance_poll(uint64_t now);
#endif
