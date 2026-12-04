#ifndef OUROS_OURHV_H
#define OUROS_OURHV_H
#include <stdbool.h>
void ourhv_init(unsigned long boot_el);
bool ourhv_command(const char *line);
#endif
