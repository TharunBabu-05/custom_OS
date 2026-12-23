#ifndef OS_DEBUG_RSP_H
#define OS_DEBUG_RSP_H
#include "exception.h"
void debug_rsp_init(uintptr_t dtb, bool requested);
bool debug_rsp_attached(void);
bool debug_rsp_command(const char *);
bool debug_rsp_exception(struct exception_frame *);
bool debug_readable(uint64_t address, bool user);
bool debug_read_byte(uint64_t address, bool user, uint8_t *out);
#endif
