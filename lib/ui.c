
#include "ui.h"

static int low(int a,int b) { return a<b ? a : b; }
static int high(int a,int b) { return a>b ? a : b; }
static int right(struct ui_rect a) { return a.x+a.w; }
static int bottom(struct ui_rect a) { return a.y+a.h; }

struct ui_rect ui_intersect(struct ui_rect a,struct ui_rect b)
{
    int x=high(a.x,b.x),y=high(a.y,b.y);
    return (struct ui_rect){x,y,high(0,low(right(a),right(b))-x),high(0,low(bottom(a),bottom(b))-y)};
}

bool ui_contains(struct ui_rect a,int x,int y)
{
    return x>=a.x && y>=a.y && x<right(a) && y<bottom(a);
}

static struct ui_rect unite(struct ui_rect a,struct ui_rect b)
{
    int x=low(a.x,b.x),y=low(a.y,b.y);
    return (struct ui_rect){x,y,high(right(a),right(b))-x,high(bottom(a),bottom(b))-y};
}

void ui_damage_add(struct ui_damage *list,struct ui_rect bounds,struct ui_rect area)
{
    area=ui_intersect(area,bounds);
    if (!area.w || !area.h) { return; }
    for (unsigned i=0;i<list->count;) {
        struct ui_rect current=list->area[i];
        struct ui_rect overlap=ui_intersect(current,area);
        bool horizontal=current.y==area.y && current.h==area.h &&
            (right(current)==area.x || right(area)==current.x);
        bool vertical=current.x==area.x && current.w==area.w &&
            (bottom(current)==area.y || bottom(area)==current.y);
        if ((!overlap.w || !overlap.h) && !horizontal && !vertical) { ++i;continue; }
        area=unite(area,current);
        list->area[i]=list->area[--list->count];
        i=0;
    }
    if (list->count==UI_DAMAGE_MAX) {
        for (unsigned i=0;i<list->count;++i) { area=unite(area,list->area[i]); }
        list->count=0;
    }
    list->area[list->count++]=area;
}

uint32_t ui_over(uint32_t old,uint32_t rgb,unsigned alpha)
{
    if (!alpha) { return old; }
    if (alpha>=255) { return 0xff000000|rgb; }
    unsigned back=255-alpha;
    uint32_t result=0xff000000;
    for (unsigned shift=0;shift<24;shift+=8) {
        unsigned value=((old>>shift&255)*back+(rgb>>shift&255)*alpha+127)/255;
        result|=value<<shift;
    }
    return result;
}

void ui_box(const struct ui *ui,struct ui_rect r,uint32_t rgb,unsigned alpha)
{
    r=ui_intersect(r,ui->clip);
    if (r.w && r.h) { ui->fill(r,rgb,alpha); }
}

void ui_label(const struct ui *ui,int x,int y,const char *text,unsigned columns)
{
    char line[96];unsigned i=0;
    for (;i<columns && i<sizeof(line)-1 && text[i];++i) { line[i]=text[i]; }
    line[i]=0;
    if (i && y+8>ui->clip.y && y<bottom(ui->clip)) { ui->text(x,y,line); }
}

bool ui_button(const struct ui *ui,struct ui_rect r,const char *text,bool selected,int x,int y)
{
    if (ui) {
        ui_box(ui,r,selected ? 0x3266a2 : 0x29415a,255);
        ui_box(ui,(struct ui_rect){r.x,r.y,r.w,1},0x9fbbd7,105);
        if (r.w>16 && r.h>=8) { ui_label(ui,r.x+8,r.y+(r.h-8)/2,text,(unsigned)(r.w-16)/8); }
    }
    return ui_contains(r,x,y);
}

unsigned ui_menu(const struct ui *ui,struct ui_rect r,const char *const *items,unsigned count,unsigned active,int x,int y)
{
    if (!count || count>(unsigned)r.w) { return count; }
    for (unsigned i=0;i<count;++i) {
        int first=r.w*(int)i/(int)count,last=r.w*(int)(i+1)/(int)count;
        if (ui_button(ui,(struct ui_rect){r.x+first,r.y,last-first-2,r.h},items[i],i==active,x,y) && !ui) { return i; }
    }
    return count;
}

static size_t length(const struct ui_textbox *box)
{
    size_t n=0;
    while (n<box->capacity && box->text[n]) { ++n; }
    return n;
}

void ui_textbox_draw(const struct ui *ui,struct ui_rect r,struct ui_textbox *box,bool focus)
{
    if (r.w<24 || r.h<12) { return; }
    unsigned columns=(unsigned)(r.w-16)/8;
    size_t n=length(box);
    if (box->caret>n) { box->caret=n; }
    if (box->view>box->caret) { box->view=box->caret; }
    if (box->caret-box->view>=columns) { box->view=box->caret-columns+1; }
    ui_box(ui,r,focus ? 0x609bdd : 0x4c657e,255);
    ui_box(ui,(struct ui_rect){r.x+1,r.y+1,r.w-2,r.h-2},0x121d2b,255);
    ui_label(ui,r.x+8,r.y+(r.h-8)/2,box->text+box->view,columns);
    if (focus) {
        int caret=r.x+8+(int)(box->caret-box->view)*8;
        ui_box(ui,(struct ui_rect){caret,r.y+r.h-6,7,2},0xbadfff,255);
    }
}

bool ui_textbox_key(struct ui_textbox *box,int key)
{
    size_t n=length(box);
    if (!box->capacity || n==box->capacity || box->caret>n) { return false; }
    switch (key) {
    case 21:box->text[0]=0;box->caret=box->view=0;return true;
    case UI_HOME:box->caret=0;return true;
    case UI_END:box->caret=n;return true;
    case UI_LEFT:if (box->caret) { --box->caret; }return true;
    case UI_RIGHT:if (box->caret<n) { ++box->caret; }return true;
    case UI_BACKSPACE:
        if (!box->caret) { return false; }
        --box->caret;
        /* fall through */
    case UI_DELETE:
        if (box->caret==n) { return false; }
        for (size_t i=box->caret;i<n;++i) { box->text[i]=box->text[i+1]; }
        return true;
    default:
        if (key<32 || key>=127 || n+1>=box->capacity) { return false; }
        for (size_t i=n+1;i>box->caret;--i) { box->text[i]=box->text[i-1]; }
        box->text[box->caret++]=(char)key;
        return true;
    }
}

static unsigned thumb(struct ui_rect r,unsigned total,unsigned visible)
{
    if (r.h<=0 || total<=visible) { return r.h>0 ? (unsigned)r.h : 0; }
    unsigned size=(unsigned)((uint64_t)(unsigned)r.h*visible/total);
    return size<12 ? (unsigned)low(r.h,12) : size;
}

void ui_scrollbar(const struct ui *ui,struct ui_rect r,unsigned position,unsigned total,unsigned visible)
{
    ui_box(ui,r,0x121d2b,255);
    if (!r.h || total<=visible) { return; }
    unsigned size=thumb(r,total,visible);
    if (position>total-visible) { position=total-visible; }
    unsigned at=(unsigned)((uint64_t)((unsigned)r.h-size)*position/(total-visible));
    ui_box(ui,(struct ui_rect){r.x+2,r.y+(int)at,r.w-4,(int)size},0x779dca,255);
}

unsigned ui_scroll_to(struct ui_rect r,int y,unsigned total,unsigned visible)
{
    if (r.h<=0 || total<=visible) { return 0; }
    unsigned size=thumb(r,total,visible),travel=(unsigned)r.h-size;
    if (!travel) { return 0; }
    int point=y-r.y-(int)size/2;
    unsigned offset=(unsigned)low(high(0,point),(int)travel);
    return (unsigned)(((uint64_t)offset*(total-visible)+travel/2)/travel);
}
