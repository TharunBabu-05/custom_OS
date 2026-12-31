#ifndef OS_FB_DESKTOP_H
#define OS_FB_DESKTOP_H
#include "ramfs.h"
#include "desktop_canvas.h"

void fb_desktop_pointer(int x, int y, bool absolute, unsigned buttons, int wheel);
struct input_gesture;
void fb_desktop_gesture(const struct input_gesture *);
bool fb_desktop_key(int key);
bool fb_desktop_backtab(void);
int fb_desktop_cycle(bool reverse);
enum { DESKTOP_COPY = CANVAS_COPY, DESKTOP_PASTE = CANVAS_PASTE };
enum { DESKTOP_LOCK = 272, DESKTOP_FILES, DESKTOP_CONTROL, DESKTOP_SCALE };
enum fs_result fb_desktop_canvas_write(uint64_t owner, uint64_t offset, const void *, size_t, size_t *);
enum fs_result fb_desktop_canvas_ioctl(uint64_t owner, unsigned request, void *data, size_t bytes);
void fb_desktop_canvas_release(uint64_t owner);
bool fb_desktop_active(void);
bool fb_desktop_locked(void);
bool fb_desktop_start(void);
void fb_desktop_stop(void);
void fb_desktop_service(void);
void fb_desktop_focus(unsigned);
void fb_desktop_output(unsigned, char);
void fb_desktop_clear(unsigned);
bool fb_desktop_size(unsigned *, unsigned *);
int fb_desktop_focus_key(void);
bool fb_desktop_command(const char *);
#endif
