
#ifndef OUROS_DESKTOP_CLIPBOARD_H
#define OUROS_DESKTOP_CLIPBOARD_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#define CLIP_NAME "desktop.clipboard"
#define CLIP_OWNER (UINT64_MAX-9)
enum { CLIP_GET=1,CLIP_SET,CLIP_CLEAR,CLIP_CAPACITY=511 };
struct clip_reply { uint32_t bytes; int32_t status; };
bool desktop_clip_start(void);
void desktop_clip_stop(void);
void desktop_clip_poll(void);
bool desktop_clip_set(const void *,size_t);
unsigned desktop_clip_get(void *,unsigned);
#endif
