#ifndef OS_QEMU_PERIPHERALS_H
#define OS_QEMU_PERIPHERALS_H
#include "block.h"
static inline bool qemu_command_is(const char *line,const char *name)
{
    while (*name && *name==*line) { ++name;++line; }
    return !*name && !*line;
}
bool qemu_nvme_command(const char *,uintptr_t dtb);
bool qemu_audio_command(const char *,uintptr_t dtb);
bool qemu_audio_streaming(void);
size_t qemu_audio_room(void);
bool qemu_audio_write(const void *,size_t);
void qemu_audio_service(void);
bool qemu_input_start(void);
int qemu_input_getc(void);
void qemu_desktop_pointer(int x,int y,bool absolute,bool down);
bool qemu_desktop_active(void);
bool qemu_desktop_start(void);
void qemu_desktop_stop(void);
void qemu_desktop_service(void);
void qemu_desktop_focus(unsigned);
void qemu_desktop_output(unsigned,char);
void qemu_desktop_clear(unsigned);
bool qemu_desktop_size(unsigned *,unsigned *);
int qemu_desktop_focus_key(void);
bool qemu_desktop_command(const char *);
#endif
