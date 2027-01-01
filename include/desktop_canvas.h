
#ifndef OUROS_DESKTOP_CANVAS_H
#define OUROS_DESKTOP_CANVAS_H
#include <stdint.h>
enum { CANVAS_WIDTH = 256, CANVAS_HEIGHT = 192, CANVAS_BYTES = CANVAS_WIDTH * CANVAS_HEIGHT * 4 };
enum { UOS_IOCTL_CANVAS_BEGIN = 33, UOS_IOCTL_CANVAS_PRESENT = 34 };
enum { UOS_IOCTL_CANVAS_INPUT = 35, CANVAS_KEY = 1, CANVAS_POINTER = 2 };
/* Coordinates are local to the receiving surface. The key field carries
 * signed steps: positive scrolls up or zooms in. */
enum { CANVAS_SCROLL = 3, CANVAS_ZOOM = 4 };
enum { UOS_IOCTL_CANVAS_REGION = 36 };
struct canvas_region {
    uint32_t x, y, width, height;
};
enum { CANVAS_COPY = 256, CANVAS_PASTE, CANVAS_CLOSE, CANVAS_BACKTAB };
/* Clipboard content identifiers. A file reference grants no file access. */
enum { CLIP_TEXT_UTF8 = 1, CLIP_FILE_PATH = 2 };
struct canvas_input {
    int32_t x, y, key;
    uint32_t kind, buttons;
};
#endif
