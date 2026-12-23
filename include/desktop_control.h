
#ifndef OUROS_DESKTOP_CONTROL_H
#define OUROS_DESKTOP_CONTROL_H
#include "ui.h"
struct desktop_settings {
    bool shadows;
    unsigned refresh_hz;
};
struct ui_rect desktop_control_bounds(void);
void desktop_control_reset(void);
void desktop_control_draw(const struct ui *, const struct desktop_settings *);
bool desktop_control_click(int x, int y, struct desktop_settings *, bool *open);
bool desktop_control_key(int key);
bool desktop_control_refresh(void);
void desktop_control_terminal(unsigned vt);
bool desktop_control_take_lock(void);
#endif
