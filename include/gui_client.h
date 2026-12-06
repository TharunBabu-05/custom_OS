#ifndef OUROS_GUI_CLIENT_H
#define OUROS_GUI_CLIENT_H
#include "desktop_canvas.h"
#include "ui.h"
#include "user.h"

#define GUI_SERVER "desktop.ourgui"
enum { GUI_WIDTH=64,GUI_HEIGHT=32,GUI_PIXELS=GUI_WIDTH*GUI_HEIGHT,
       GUI_BYTES=GUI_PIXELS*2,GUI_WINDOWS=4,GUI_VERSION=1,GUI_CLIPBOARD_BYTES=128 };
enum { GUI_OPEN=1,GUI_PRESENT,GUI_CLOSE,GUI_REPLY,GUI_INPUT,GUI_CLIPBOARD_GET,GUI_CLIPBOARD_SET,GUI_PING };
struct gui_message {
    uint32_t version,op;
    int32_t status,x,y,w,h;
    struct canvas_input event;
    char text[GUI_CLIPBOARD_BYTES];
};
struct gui_client {
    int socket,file;
    uint16_t *pixels;
    char path[48];
    int64_t next_ping;
};
bool gui_open(struct gui_client *,const char *title);
bool gui_present(const struct gui_client *,struct ui_rect damage);
bool gui_next(struct gui_client *,struct canvas_input *,unsigned timeout_ms);
bool gui_clipboard(const struct gui_client *,char text[GUI_CLIPBOARD_BYTES],bool copy);
void gui_close(struct gui_client *);
void gui_text(uint16_t *pixels,unsigned x,unsigned y,const char *text,uint16_t ink);
#endif
