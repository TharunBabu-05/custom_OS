
#include "ui.h"
#include "../drivers/display/font8x8.h"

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

static uint64_t tiles_mask(unsigned first,unsigned end)
{
    uint64_t upper=end==UI_TILE_COLUMNS ? UINT64_MAX : (UINT64_C(1)<<end)-1;
    return upper & (UINT64_MAX<<first);
}

static bool tiles_supported(struct ui_rect bounds)
{
    return bounds.w>0 && bounds.w<=UI_TILE_SIZE*UI_TILE_COLUMNS &&
           bounds.h>0 && bounds.h<=UI_TILE_SIZE*UI_TILE_ROWS;
}

bool ui_tiles_mark(struct ui_tiles *tiles,struct ui_rect bounds,struct ui_rect area)
{
    if (!tiles_supported(bounds)) { return false; }
    area=ui_intersect(bounds,area);
    if (!area.w || !area.h) { return false; }
    unsigned first=(unsigned)(area.x-bounds.x)/UI_TILE_SIZE;
    unsigned end=(unsigned)(right(area)-bounds.x-1)/UI_TILE_SIZE+1;
    uint64_t mask=tiles_mask(first,end);
    unsigned top=(unsigned)(area.y-bounds.y)/UI_TILE_SIZE;
    unsigned last=(unsigned)(bottom(area)-bounds.y-1)/UI_TILE_SIZE;
    for (unsigned y=top;y<=last;++y) { tiles->rows[y]|=mask; }
    return true;
}

bool ui_tiles_take(struct ui_tiles *tiles,struct ui_rect bounds,struct ui_rect *out)
{
    if (!tiles_supported(bounds)) { return false; }
    unsigned rows=((unsigned)bounds.h+UI_TILE_SIZE-1)/UI_TILE_SIZE;
    for (unsigned y=0;y<rows;++y) {
        uint64_t bits=tiles->rows[y];
        if (!bits) { continue; }
        unsigned first=(unsigned)__builtin_ctzll(bits),end=first+1;
        while (end<UI_TILE_COLUMNS && (bits & (UINT64_C(1)<<end))) { ++end; }
        uint64_t mask=tiles_mask(first,end);
        unsigned last=y;
        do { tiles->rows[last++]&=~mask; } while (last<rows && (tiles->rows[last]&mask)==mask);
        *out=ui_intersect(bounds,(struct ui_rect){bounds.x+(int)first*UI_TILE_SIZE,
            bounds.y+(int)y*UI_TILE_SIZE,(int)(end-first)*UI_TILE_SIZE,(int)(last-y)*UI_TILE_SIZE});
        return true;
    }
    return false;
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

bool ui_dialog(const struct ui *ui,struct ui_rect r,const char *title,const char *message,int x,int y)
{
    if (r.w<96 || r.h<72) { return false; }
    if (ui) {
        ui_box(ui,r,0x18273a,255);
        ui_box(ui,(struct ui_rect){r.x,r.y,r.w,23},0x26548a,255);
        unsigned columns=(unsigned)(r.w-24)/8;
        ui_label(ui,r.x+12,r.y+8,title,columns);
        ui_label(ui,r.x+12,r.y+34,message,columns);
    }
    return ui_button(ui,(struct ui_rect){right(r)-76,bottom(r)-32,64,22},"OK",true,x,y);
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

void ui_scene_init(struct ui_scene *scene,struct ui_widget *widgets,unsigned count)
{
    *scene=(struct ui_scene){.widgets=widgets,.count=count,.focus=count,.pressed=count};
}

void ui_scene_draw(const struct ui_scene *scene,const struct ui *ui)
{
    for (unsigned i=0;i<scene->count;++i) {
        struct ui_widget *w=&scene->widgets[i];
        switch (w->kind) {
        case UI_WIDGET_BUTTON:
            (void)ui_button(ui,w->bounds,w->label,i==scene->focus,-1,-1);break;
        case UI_WIDGET_INPUT:
            if (w->input) { ui_textbox_draw(ui,w->bounds,w->input,i==scene->focus); }break;
        case UI_WIDGET_MENU:case UI_WIDGET_DOCK:
            (void)ui_menu(ui,w->bounds,w->items,w->count,w->selected,-1,-1);break;
        case UI_WIDGET_SCROLL:
            ui_scrollbar(ui,w->bounds,w->selected,w->total,w->visible);break;
        }
    }
}

unsigned ui_scene_pointer(struct ui_scene *scene,int x,int y,bool down)
{
    unsigned hit=scene->count;
    for (unsigned i=scene->count;i;i--) {
        if (ui_contains(scene->widgets[i-1].bounds,x,y)) { hit=i-1;break; }
    }
    bool was_down=scene->pointer_down;
    scene->pointer_down=down;
    if (down && !was_down) { scene->focus=scene->pressed=hit; }
    unsigned picked=scene->pressed;
    if (!down) { scene->pressed=scene->count; }
    if (picked==scene->count) { return scene->count; }
    struct ui_widget *w=&scene->widgets[picked];
    if (w->kind==UI_WIDGET_SCROLL && down) {
        w->selected=ui_scroll_to(w->bounds,y,w->total,w->visible);return picked;
    }
    if (down || !was_down || hit!=picked) { return scene->count; }
    if (w->kind==UI_WIDGET_MENU || w->kind==UI_WIDGET_DOCK) {
        unsigned item=ui_menu(NULL,w->bounds,w->items,w->count,w->selected,x,y);
        if (item==w->count) { return scene->count; }
        w->selected=item;
    }
    return picked;
}

bool ui_scene_key(struct ui_scene *scene,int key)
{
    if (key=='\t' && scene->count) {
        scene->focus=scene->focus+1>=scene->count ? 0 : scene->focus+1;
        return true;
    }
    if (scene->focus>=scene->count) { return false; }
    struct ui_widget *w=&scene->widgets[scene->focus];
    return w->kind==UI_WIDGET_INPUT && w->input && ui_textbox_key(w->input,key);
}

static uint16_t blend565(uint16_t base,uint16_t ink,unsigned coverage)
{
    unsigned background=4-coverage;
    unsigned r=((base>>11)*background+(ink>>11)*coverage+2)/4;
    unsigned g=(((base>>5)&63)*background+((ink>>5)&63)*coverage+2)/4;
    unsigned b=((base&31)*background+(ink&31)*coverage+2)/4;
    return (uint16_t)(r<<11|g<<5|b);
}

void ui_text565(uint16_t *pixels,unsigned width,unsigned height,unsigned stride,
                unsigned x,unsigned y,const char *text,uint16_t ink,unsigned size)
{
    if (!pixels || !text || (size!=8 && size!=16 && size!=32) || stride<width || x>=width || y>=height ||
        height>SIZE_MAX/stride) { return; }
    unsigned dx=size==32 ? 2 : 1,dy=size/8;
    for (;*text && x<width;++text) {
        unsigned ch=(unsigned char)*text;
        const uint8_t *glyph=font[(ch<32 || ch>126 ? '?' : ch)-32];
        unsigned mask=0;
        for (unsigned row=0;row<8;++row) { mask|=glyph[row]; }
        unsigned left=0,right=0;
        if (mask) {
            while (!(mask&(1u<<left))) { ++left; }
            right=7;
            while (!(mask&(1u<<right))) { --right; }
        }
        unsigned advance=mask ? (right-left+2)*dx : 4*dx;
        for (unsigned row=0;mask && row<size+1 && row<height-y;++row) {
            for (unsigned col=0;col<advance && col<width-x;++col) {
                unsigned coverage=0;
                for (unsigned iy=0;iy<2;++iy) {
                    unsigned sy=2*row+iy;
                    if (!sy) { continue; }
                    unsigned gy=(sy-1)/(2*dy);
                    for (unsigned ix=0;ix<2;++ix) {
                        unsigned sx=2*col+ix;
                        if (!sx) { continue; }
                        unsigned gx=(sx-1)/(2*dx)+left;
                        if (gy<8 && gx<=right) { coverage+=(glyph[gy]>>gx)&1u; }
                    }
                }
                if (coverage) {
                    uint16_t *pixel=pixels+(size_t)(y+row)*stride+x+col;
                    *pixel=blend565(*pixel,ink,coverage);
                }
            }
        }
        if (advance>=width-x) { break; }
        x+=advance;
    }
}
