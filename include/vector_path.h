
#ifndef OUROS_VECTOR_PATH_H
#define OUROS_VECTOR_PATH_H
#include "ui.h"
enum vector_verb { VECTOR_MOVE, VECTOR_LINE, VECTOR_QUAD, VECTOR_CUBIC, VECTOR_CLOSE };
struct vector_step {
    enum vector_verb verb;
    int x1, y1, x2, y2, x3, y3;
};
enum desktop_icon { DESKTOP_TERMINAL, DESKTOP_FOLDER, DESKTOP_FILE, DESKTOP_SETTINGS, DESKTOP_CUBE };
/* Normalized path coordinates go from 0 through 256. Multiple closed
 * contours use the even-odd fill rule. The destination is up to 128 x 128. */
bool vector_fill(const struct ui *, struct ui_rect, const struct vector_step *, unsigned, uint32_t);
bool vector_svg_path(const struct ui *, struct ui_rect, const char *path, uint32_t);
void vector_icon(const struct ui *, struct ui_rect, enum desktop_icon, uint32_t);
#endif
