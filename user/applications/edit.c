#include "text_io.h"

enum { EDIT_BYTES=512, COMMAND_BYTES=128 };
struct document { char text[EDIT_BYTES];size_t used;bool changed; };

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

static bool list(const struct document *doc)
{
    unsigned index=0;
    for (size_t first=0;first<doc->used;) {
        size_t end=line_end(doc,first);
        if (!text_unsigned(++index) || uos_puts("  ")!=2 ||
            !text_write(doc->text+first,end-first) || uos_puts("\n")!=1) { return false; }
        first=end+1;
    }
    return true;
}

static bool splice(struct document *doc,size_t first,size_t last,const char *text,size_t bytes,bool newline)
{
    size_t from=last,to=first+bytes+newline,tail=doc->used-last;
    if (to+tail>sizeof(doc->text)) { uos_puts("edit: 512-byte limit\n");return false; }
    if (to>from) {
        for (size_t i=tail;i>0;--i) { doc->text[to+i-1]=doc->text[from+i-1]; }
    } else {
        for (size_t i=0;i<tail;++i) { doc->text[to+i]=doc->text[from+i]; }
    }
    for (size_t i=0;i<bytes;++i) { doc->text[first+i]=text[i]; }
    if (newline) { doc->text[to-1]='\n'; }
    doc->used=to+tail;doc->changed=true;
    return true;
}

static void append(struct document *doc,const char *text)
{
    size_t start=doc->used,bytes=uos_length(text);
    bool separator=start && doc->text[start-1]!='\n';
    if (start+separator+bytes+1>sizeof(doc->text)) { uos_puts("edit: 512-byte limit\n");return; }
    if (separator) { doc->text[doc->used++]='\n'; }
    (void)splice(doc,doc->used,doc->used,text,bytes,true);
}

static char *split(char *text)
{
    while (*text && *text!=' ') { ++text; }
    if (*text) { *text++=0; }
    return text;
}

static void change_line(struct document *doc,char *number,bool remove)
{
    char *text=split(number);
    unsigned wanted;
    if (!text_count(number,EDIT_BYTES,&wanted) || !wanted || (remove && *text)) {
        uos_puts(remove ? "Usage: del LINE\n" : "Usage: set LINE TEXT\n");return;
    }
    size_t first=0;
    for (unsigned i=1;i<wanted && first<doc->used;++i) { first=line_end(doc,first)+1; }
    if (first>=doc->used) { uos_puts("edit: line does not exist\n");return; }
    size_t end=line_end(doc,first);
    bool newline=end<doc->used;
    (void)splice(doc,first,end+newline,text,remove ? 0 : uos_length(text),!remove && newline);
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
    struct document doc;
    doc.changed=false;
    if (uos_statfs(path,&volume) || (volume.flags&UOS_FS_READONLY) || !load(path,&doc)) {
        uos_puts("edit: need an existing writable ASCII text file up to 512 bytes\n");return 1;
    }
    uos_puts("Editor commands: list, add TEXT, set LINE TEXT, del LINE, save, quit, discard\n");
    for (;;) {
        uos_puts("edit> ");
        int64_t result=uos_readline(line,sizeof(line));
        if (result==UOS_EOF) {
            if (doc.changed) { uos_puts("edit: unsaved edits discarded\n"); }
            return doc.changed;
        }
        if (result==UOS_EINTR) { return 1; }
        if (result<0) { uos_puts("edit: input rejected\n");continue; }
        if (!result) { continue; }
        char *arg=split(line);
        if (text_equal(line,"add")) { append(&doc,arg); }
        else if (text_equal(line,"set") || text_equal(line,"del")) { change_line(&doc,arg,line[0]=='d'); }
        else if (*arg) { uos_puts("edit: unexpected arguments\n"); }
        else if (text_equal(line,"list")) { if (!list(&doc)) { return 1; } }
        else if (text_equal(line,"discard")) { return 0; }
        else if (text_equal(line,"quit")) {
            if (!doc.changed) { return 0; }
            uos_puts("edit: save or discard unsaved changes\n");
        } else if (text_equal(line,"save")) {
            if (doc.changed && uos_replace(path,doc.text,doc.used)!=(int64_t)doc.used) {
                uos_puts("edit: save failed, changes kept in memory\n");continue;
            }
            doc.changed=false;uos_puts("Saved.\n");
        } else { uos_puts("edit: unknown command\n"); }
    }
}
