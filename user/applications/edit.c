#include "text_io.h"

enum { EDIT_BYTES=512, COMMAND_BYTES=128 };
struct document { unsigned char text[EDIT_BYTES];size_t used; };
struct editor { struct document doc,saved,previous;bool has_previous,undone; };

static bool load(const char *path,struct document *doc)
{
    struct uos_file_info info;
    int64_t fd=uos_open(path,UOS_READ);
    if (fd<0) { return false; }
    uint64_t handle=(uint64_t)fd;
    bool good=!uos_fstat(handle,&info) && info.bytes<=sizeof(doc->text) &&
        uos_read(handle,doc->text,(size_t)info.bytes)==(int64_t)info.bytes;
    if (uos_close(handle) || !good) { return false; }
    doc->used=(size_t)info.bytes;
    for (size_t i=0;i<doc->used;++i) {
        char c=doc->text[i];
        if (c!='\n' && c!='\t' && (c<' ' || c>'~')) { return false; }
    }
    return true;
}

static size_t line_end(const struct document *doc,size_t first)
{
    while (first<doc->used && doc->text[first]!='\n') { ++first; }
    return first;
}

static bool dirty(const struct editor *edit)
{
    return text_compare(edit->doc.text,edit->doc.used,edit->saved.text,edit->saved.used)!=0;
}

static bool contains(const unsigned char *line,size_t length,const char *query,size_t bytes)
{
    if (bytes>length) { return false; }
    for (size_t i=0;i<=length-bytes;++i) {
        if (!text_compare(line+i,bytes,(const unsigned char *)query,bytes)) { return true; }
    }
    return false;
}

static bool list(const struct document *doc,const char *query)
{
    unsigned index=0,matches=0;
    size_t bytes=uos_length(query);
    for (size_t first=0;first<doc->used;) {
        size_t end=line_end(doc,first);
        ++index;
        if (!bytes || contains(doc->text+first,end-first,query,bytes)) {
            ++matches;
            if (!text_unsigned(index) || uos_puts("  ")!=2 ||
                !text_write(doc->text+first,end-first) || uos_puts("\n")!=1) { return false; }
        }
        first=end+1;
    }
    if (bytes && !matches) { uos_puts("No matching lines.\n"); }
    return true;
}

static void splice(struct editor *edit,size_t first,size_t last,const char *text,size_t bytes,bool newline)
{
    struct document *doc=&edit->doc;
    size_t from=last,to=first+bytes+newline,tail=doc->used-last;
    if (to+tail>sizeof(doc->text)) { uos_puts("edit: 512-byte limit\n");return; }
    edit->previous=*doc;edit->has_previous=true;edit->undone=false;
    if (to>from) {
        for (size_t i=tail;i>0;--i) { doc->text[to+i-1]=doc->text[from+i-1]; }
    } else {
        for (size_t i=0;i<tail;++i) { doc->text[to+i]=doc->text[from+i]; }
    }
    for (size_t i=0;i<bytes;++i) { doc->text[first+i]=text[i]; }
    if (newline) { doc->text[to-1]='\n'; }
    doc->used=to+tail;
}

static void append(struct editor *edit,const char *text)
{
    size_t start=edit->doc.used,bytes=uos_length(text);
    if (start && edit->doc.text[start-1]!='\n') {
        char separated[COMMAND_BYTES];
        separated[0]='\n';
        for (size_t i=0;i<bytes;++i) { separated[i+1]=text[i]; }
        splice(edit,start,start,separated,bytes+1,true);
    } else { splice(edit,start,start,text,bytes,true); }
}

static char *split(char *text)
{
    while (*text && *text!=' ') { ++text; }
    if (*text) { *text++=0; }
    return text;
}

static void change_line(struct editor *edit,char *number,char operation)
{
    char *text=split(number);
    unsigned wanted;
    if (!text_count(number,EDIT_BYTES,&wanted) || !wanted || (operation=='d' && *text)) {
        uos_puts("edit: expected a line number\n");return;
    }
    struct document *doc=&edit->doc;
    size_t first=0;
    for (unsigned i=1;i<wanted && first<doc->used;++i) { first=line_end(doc,first)+1; }
    if (first>=doc->used) { uos_puts("edit: line does not exist\n");return; }
    if (operation=='i') { splice(edit,first,first,text,uos_length(text),true);return; }
    size_t end=line_end(doc,first);
    bool newline=end<doc->used;
    splice(edit,first,end+newline,text,operation=='d' ? 0 : uos_length(text),operation!='d' && newline);
}

static void history(struct editor *edit,bool redo)
{
    if (!edit->has_previous || redo!=edit->undone) {
        uos_puts(redo ? "Nothing to redo.\n" : "Nothing to undo.\n");return;
    }
    struct document current=edit->doc;
    edit->doc=edit->previous;
    edit->previous=current;
    edit->undone=!redo;
}

enum { SCREEN_COLS=80,SCREEN_ROWS=24,DOC_PAGE=4096 };
struct screen_doc {
    unsigned char *text;
    size_t used,limit,cursor,top,column;
    unsigned pages,width,height;
    bool dirty;
    const char *status;
};

static bool screen_reserve(struct screen_doc *doc,size_t used)
{
    if (used>doc->limit) { return false; }
    unsigned pages=(unsigned)((used+DOC_PAGE-1)/DOC_PAGE);
    if (!pages) { pages=1; }
    if (pages<=doc->pages) { return true; }
    if (doc->text) {
        if (uos_resize_pages(doc->text,pages)) { return false; }
    } else {
        int64_t address=uos_alloc_pages(pages);
        if (address<0) { return false; }
        doc->text=(unsigned char *)(uintptr_t)address;
    }
    doc->pages=pages;
    return true;
}

static bool screen_load(struct screen_doc *doc,const char *path)
{
    int64_t fd=uos_open(path,UOS_READ);
    if (fd<0) { return false; }
    struct uos_file_info info;
    bool ok=!uos_fstat((uint64_t)fd,&info) && screen_reserve(doc,info.bytes);
    if (ok) {
        doc->used=(size_t)info.bytes;
        for (size_t at=0;ok && at<doc->used;) {
            size_t chunk=doc->used-at<TEXT_IO_BYTES ? doc->used-at : TEXT_IO_BYTES;
            ok=uos_read((uint64_t)fd,doc->text+at,chunk)==(int64_t)chunk;
            at+=chunk;
        }
    }
    if (uos_close((uint64_t)fd) || !ok) { return false; }
    for (size_t i=0;i<doc->used;++i) {
        unsigned char c=doc->text[i];
        if (c!='\n' && c!='\t' && (c<' ' || c>'~')) { return false; }
    }
    return true;
}

static size_t screen_line_start(const struct screen_doc *doc,size_t at)
{
    while (at && doc->text[at-1]!='\n') { --at; }
    return at;
}

static size_t screen_line_end(const struct screen_doc *doc,size_t at)
{
    while (at<doc->used && doc->text[at]!='\n') { ++at; }
    return at;
}

static bool screen_draw(struct screen_doc *doc)
{
    size_t row_start=screen_line_start(doc,doc->cursor),column=doc->cursor-row_start;
    if (doc->top>row_start) { doc->top=row_start; }
    unsigned row=1;
    for (size_t at=doc->top;at<row_start;++row) { at=screen_line_end(doc,at)+1; }
    while (row>doc->height) { doc->top=screen_line_end(doc,doc->top)+1;--row; }
    if (column<doc->column) { doc->column=column; }
    if (column-doc->column>=doc->width) { doc->column=column-doc->width+1; }
    char frame[SCREEN_ROWS*(SCREEN_COLS+5)];
    size_t used=0,next=doc->top;
    static const char home[]="\033[H";
    for (unsigned i=0;i<sizeof(home)-1;++i) { frame[used++]=home[i]; }
    for (unsigned i=0;i<doc->height;++i) {
        size_t end=screen_line_end(doc,next),at=next+doc->column;
        for (unsigned c=0;c<doc->width && at<end;++c,++at) {
            frame[used++]=(char)(doc->text[at]=='\t' ? ' ' : doc->text[at]);
        }
        frame[used++]='\033';frame[used++]='[';frame[used++]='K';
        frame[used++]='\r';frame[used++]='\n';
        next=end+(end<doc->used);
    }
    const char *status=doc->status ? doc->status : doc->dirty ? "Edited  ^S Save  ^Q Quit  ^X Discard" :
                                                              "Edit  ^S Save  ^Q Quit  ^X Discard";
    for (unsigned i=0;i<doc->width && status[i];++i) { frame[used++]=status[i]; }
    frame[used++]='\033';frame[used++]='[';frame[used++]='K';
    return text_write(frame,used) && uos_puts("\033[")==2 && text_unsigned(row) && uos_puts(";")==1 &&
           text_unsigned((unsigned)(column-doc->column)+1) && uos_puts("H")==1;
}

static void screen_key(struct screen_doc *doc,int64_t key)
{
    size_t pos=doc->cursor;
    if (key==UOS_KEY_LEFT && pos) { --doc->cursor; }
    else if (key==UOS_KEY_RIGHT && pos<doc->used) { ++doc->cursor; }
    else if (key==UOS_KEY_HOME) { doc->cursor=screen_line_start(doc,pos); }
    else if (key==UOS_KEY_END) { doc->cursor=screen_line_end(doc,pos); }
    else if (key==UOS_KEY_UP || key==UOS_KEY_DOWN) {
        size_t first=screen_line_start(doc,pos),end=screen_line_end(doc,pos);
        if ((key==UOS_KEY_UP && !first) || (key==UOS_KEY_DOWN && end==doc->used)) { return; }
        size_t target=key==UOS_KEY_UP ? screen_line_start(doc,first-1) : end+1;
        size_t width=screen_line_end(doc,target)-target,column=pos-first;
        doc->cursor=target+(column<width ? column : width);
    } else if (key==UOS_KEY_DELETE || key==8 || key==127) {
        if (key==UOS_KEY_DELETE ? pos==doc->used : pos==0) { return; }
        if (key!=UOS_KEY_DELETE) { --pos; }
        --doc->used;
        for (size_t i=pos;i<doc->used;++i) { doc->text[i]=doc->text[i+1]; }
        doc->cursor=pos;doc->dirty=true;
    } else if (key=='\n' || key=='\t' || (key>=' ' && key<='~')) {
        if (!screen_reserve(doc,doc->used+1)) { doc->status="File or memory limit reached";return; }
        for (size_t i=doc->used;i>pos;--i) { doc->text[i]=doc->text[i-1]; }
        doc->text[pos]=(unsigned char)key;++doc->used;++doc->cursor;doc->dirty=true;
    }
}

static int screen_edit(const char *path,const struct uos_terminal_info *terminal)
{
    struct uos_fs_info volume;
    struct uos_memory_info memory;
    if (terminal->columns<8 || terminal->rows<3 || uos_statfs(path,&volume) ||
        (volume.flags&UOS_FS_READONLY) || uos_memory_info(&memory)) { return 1; }
    size_t limit=memory.limit_pages*DOC_PAGE;
    struct screen_doc doc={.limit=volume.max_write_bytes<limit ? (size_t)volume.max_write_bytes : limit,
        .width=(terminal->columns<SCREEN_COLS ? terminal->columns : SCREEN_COLS)-1,
        .height=(terminal->rows<SCREEN_ROWS ? terminal->rows : SCREEN_ROWS)-1};
    int result=1;
    if (!screen_load(&doc,path)) { uos_puts("edit: cannot open writable ASCII text\n");goto done; }
    uos_puts("\033[2J");
    while (screen_draw(&doc)) {
        int64_t key;
        do { key=uos_readkey(UOS_KEY_TIMEOUT_MAX_MS); } while (key==UOS_ETIMEDOUT);
        doc.status=NULL;
        if (key<0) { break; }
        if (key==24 || (key==17 && !doc.dirty)) { result=0;break; }
        if (key==17) { doc.status="Unsaved changes  ^S Save  ^X Discard"; }
        else if (key==19) {
            if (uos_replace(path,doc.text,doc.used)==(int64_t)doc.used) {
                doc.dirty=false;doc.status="Saved";
            } else { doc.status="Save failed"; }
        } else { screen_key(&doc,key); }
    }
    uos_puts("\033[2J\033[H");
done:
    if (doc.text && uos_free_pages(doc.text)) { return 1; }
    return result;
}

int app_main(void)
{
    char path[256],line[COMMAND_BYTES],option[8];
    struct uos_terminal_info terminal;
    int64_t argc=uos_argc();
    bool screen=argc==3 && uos_arg(1,option,sizeof(option))>0 && text_equal(option,"-v");
    if (argc!=(screen ? 3 : 2) || uos_arg(screen ? 2 : 1,path,sizeof(path))<=0) {
        uos_puts("Usage: edit [-v] PATH\n");return 2;
    }
    if (uos_terminal_info(&terminal) || (terminal.flags&UOS_TERMINAL_OUTPUT_FILE)) {
        uos_puts("edit: requires an interactive terminal\n");return 1;
    }
    if (screen) { return screen_edit(path,&terminal); }
    struct uos_fs_info volume;
    struct editor edit={0};
    if (uos_statfs(path,&volume) || (volume.flags&UOS_FS_READONLY) || !load(path,&edit.doc)) {
        uos_puts("edit: need an existing writable ASCII text file up to 512 bytes\n");return 1;
    }
    edit.saved=edit.doc;
    uos_puts("edit: list | find TEXT | add TEXT | insert LINE TEXT | set LINE TEXT | del LINE\n"
             "      undo | redo | status | save | quit | discard\n");
    for (;;) {
        uos_puts("edit> ");
        int64_t result=uos_readline(line,sizeof(line));
        if (result==UOS_EOF) {
            if (!dirty(&edit)) { return 0; }
            uos_puts("edit: unsaved edits discarded\n");return 1;
        }
        if (result==UOS_EINTR) { return 1; }
        if (result<0) { uos_puts("edit: input rejected\n");continue; }
        if (!result) { continue; }
        char *arg=split(line);
        if (text_equal(line,"add")) { append(&edit,arg); }
        else if (text_equal(line,"set") || text_equal(line,"del") || text_equal(line,"insert")) { change_line(&edit,arg,line[0]); }
        else if (text_equal(line,"find")) {
            if (!*arg) { uos_puts("Usage: find TEXT\n"); }
            else if (!list(&edit.doc,arg)) { return 1; }
        }
        else if (*arg) { uos_puts("edit: unexpected arguments\n"); }
        else if (text_equal(line,"list")) { if (!list(&edit.doc,"")) { return 1; } }
        else if (text_equal(line,"undo") || text_equal(line,"redo")) { history(&edit,line[0]=='r'); }
        else if (text_equal(line,"status")) { uos_puts(dirty(&edit) ? "Unsaved changes.\n" : "No unsaved changes.\n"); }
        else if (text_equal(line,"discard")) { return 0; }
        else if (text_equal(line,"quit")) {
            if (!dirty(&edit)) { return 0; }
            uos_puts("edit: save or discard unsaved changes\n");
        } else if (text_equal(line,"save")) {
            if (dirty(&edit) && uos_replace(path,edit.doc.text,edit.doc.used)!=(int64_t)edit.doc.used) {
                uos_puts("edit: save failed, changes kept in memory\n");continue;
            }
            edit.saved=edit.doc;uos_puts("Saved.\n");
        } else { uos_puts("edit: unknown command\n"); }
    }
}
