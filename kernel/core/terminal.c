#include "terminal.h"
#include "console.h"
bool terminal_begin(struct terminal_line *l,unsigned capacity)
{
    if (!l) { return false; }*l=(struct terminal_line){0};
    if (capacity<2 || capacity>TERMINAL_BYTES) { return false; }l->capacity=capacity;return true;
}
static enum terminal_action delete_at(struct terminal_line *l)
{
    if (l->cursor==l->length) { return TERM_NONE; }
    --l->length;
    for (unsigned i=l->cursor;i<=l->length;++i) { l->bytes[i]=l->bytes[i+1]; }
    return TERM_REDRAW;
}
static enum terminal_action cursor_key(struct terminal_line *l,int ch)
{
    unsigned was=l->cursor;
    switch (ch) {
    case 'A': return TERM_UP;
    case 'B': return TERM_DOWN;
    case 'C': if (l->cursor<l->length) { ++l->cursor; } break;
    case 'D': if (l->cursor) { --l->cursor; } break;
    case 'H': l->cursor=0;break;
    case 'F': l->cursor=l->length;break;
    case '~':
        if (l->key=='3') { return delete_at(l); }
        if (l->key=='1' || l->key=='7') { l->cursor=0; }
        if (l->key=='4' || l->key=='8') { l->cursor=l->length; }
        break;
    }
    return was==l->cursor ? TERM_NONE : TERM_REDRAW;
}
enum terminal_action terminal_feed(struct terminal_line *l,int ch)
{
    if (!l || !l->capacity || l->done) { return TERM_NONE; }
    if (ch==CONSOLE_RX_ERROR) { l->done=true;return TERM_RX_REJECT; }
    if (ch==3) { l->done=true;return TERM_CANCEL; }
    if (ch==4 && !l->length && !l->overflow) { l->done=true;return TERM_EOF; }
    if (ch=='\n' || ch=='\r') { l->done=true;return l->overflow ? TERM_REJECT : TERM_LINE; }
    if (ch==21) {
        for (unsigned i=0;i<TERMINAL_BYTES;++i) { l->bytes[i]=0; }
        l->length=l->cursor=l->escape=0;l->overflow=false;return TERM_CLEAR;
    }
    if (l->overflow) { return TERM_NONE; }
    if (ch>=CONSOLE_KEY_UP && ch<=CONSOLE_KEY_DELETE) {
        l->escape=0;l->key='3';return cursor_key(l,"ABCDHF~"[ch-CONSOLE_KEY_UP]);
    }
    if (ch==27) { l->escape=1;l->key=0;return TERM_NONE; }
    if (l->escape==1) {
        l->escape=0;
        if (ch=='[' || ch=='O') { l->escape=2;return TERM_NONE; }
    } else if (l->escape) {
        if (ch>=' ' && ch<'@') {
            l->key=l->escape==2 ? (unsigned char)ch : 0;l->escape=3;return TERM_NONE;
        }
        l->escape=0;
        if (ch>='@' && ch<='~') {
            if (!l->key || ch=='~') { return cursor_key(l,ch); }
            return TERM_NONE;
        }
    }
    if (ch==1 || ch==5) { return cursor_key(l,ch==1 ? 'H' : 'F'); }
    if (ch==11) {
        if (l->cursor==l->length) { return TERM_NONE; }
        l->bytes[l->cursor]=0;l->length=l->cursor;return TERM_REDRAW;
    }
    if (ch==23) {
        unsigned end=l->cursor;
        while (l->cursor && l->bytes[l->cursor-1]==' ') { --l->cursor; }
        while (l->cursor && l->bytes[l->cursor-1]!=' ') { --l->cursor; }
        if (end==l->cursor) { return TERM_NONE; }
        unsigned removed=end-l->cursor;
        l->length-=removed;
        for (unsigned i=l->cursor;i<=l->length;++i) { l->bytes[i]=l->bytes[i+removed]; }
        return TERM_REDRAW;
    }
    if (ch=='\t') { return TERM_COMPLETE; }
    if (ch==8 || ch==127) {
        if (!l->cursor) { return TERM_NONE; }
        bool at_end=l->cursor==l->length;--l->cursor;
        enum terminal_action action=delete_at(l);
        return at_end ? TERM_ERASE : action;
    }
    if (ch<32 || ch>126) { return TERM_NONE; }
    if (l->length==l->capacity-1) { l->overflow=true;return TERM_NONE; }
    bool at_end=l->cursor==l->length;
    for (unsigned i=++l->length;i>l->cursor;--i) { l->bytes[i]=l->bytes[i-1]; }
    l->bytes[l->cursor++]=(char)ch;return at_end ? TERM_ECHO : TERM_REDRAW;
}
