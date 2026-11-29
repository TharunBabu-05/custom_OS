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

int app_main(void)
{
    char path[256],line[COMMAND_BYTES];
    struct uos_terminal_info terminal;
    if (uos_argc()!=2 || uos_arg(1,path,sizeof(path))<=0) { uos_puts("Usage: edit PATH\n");return 2; }
    if (uos_terminal_info(&terminal) || (terminal.flags&UOS_TERMINAL_OUTPUT_FILE)) {
        uos_puts("edit: requires an interactive terminal\n");return 1;
    }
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
