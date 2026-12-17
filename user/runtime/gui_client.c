#include "gui_client.h"
#include "libc.h"
#include "../../drivers/display/font8x8.h"

static bool send(const struct gui_client *client,const struct gui_message *message,int file)
{
    struct uos_local_message packet={
        .data=(uintptr_t)message,.bytes=sizeof(*message),.fd=file,
        .rights=file<0 ? 0 : UOS_READ,.name=GUI_SERVER
    };
    return uos_sendmsg((unsigned)client->socket,&packet)==sizeof(*message);
}
static bool receive(const struct gui_client *client,struct gui_message *message,unsigned ms)
{
    struct uos_poll_fd ready={.fd=client->socket,.events=UOS_EVENT_READ};
    if (uos_poll(&ready,1,ms)<=0) { return false; }
    struct uos_local_message packet={.data=(uintptr_t)message,.bytes=sizeof(*message),.fd=-1};
    int64_t bytes=uos_recvmsg((unsigned)client->socket,&packet);
    if (packet.fd>=0) { (void)uos_nfd_close((unsigned)packet.fd); }
    return bytes==sizeof(*message) && !packet.flags && packet.fd<0 &&
        !strcmp(packet.name,GUI_SERVER) && message->version==GUI_VERSION;
}
static void queue_input(struct gui_client *client,struct canvas_input event)
{
    unsigned capacity=sizeof(client->events)/sizeof(*client->events);
    if (client->event_count==capacity) {
        client->event_head=(client->event_head+1)%capacity;--client->event_count;
    }
    client->events[(client->event_head+client->event_count++)%capacity]=event;
}
static bool accepted(struct gui_client *client,unsigned operation,char *text)
{
    int64_t end=uos_time_ms()+1500;
    do {
        struct gui_message reply;
        if (!receive(client,&reply,100)) { continue; }
        if (reply.op==GUI_INPUT) { queue_input(client,reply.event);continue; }
        if (reply.op==GUI_REPLY && (unsigned)reply.x==operation) {
            if (text && !reply.status) { memcpy(text,reply.text,sizeof(reply.text)); }
            return reply.status==0;
        }
    } while (uos_time_ms()<end);
    return false;
}
bool gui_open(struct gui_client *client,const char *title)
{
    *client=(struct gui_client){.socket=-1,.file=-1};
    unsigned long long pid=(unsigned long long)uos_getpid();
    char endpoint[40];
    snprintf(endpoint,sizeof(endpoint),"ourgui.%llu",pid);
    char path[48];
    snprintf(path,sizeof(path),"/tmp/gui.%llu",pid);
    int64_t socket=uos_socket(UOS_AF_UNIX,UOS_SOCK_DGRAM,0);
    if (socket<0) { return false; }
    client->socket=(int)socket;
    if (uos_bind((unsigned)socket,endpoint)) { goto fail; }
    int64_t file=uos_nfd_open(path,UOS_READ|UOS_WRITE|UOS_CREATE|UOS_EXCL|UOS_CLOEXEC);
    if (file<0) { goto fail; }
    strcpy(client->path,path);
    client->file=(int)file;
    const unsigned char blank[512]={0};
    for (unsigned offset=0;offset<GUI_BYTES;offset+=sizeof(blank)) {
        if (uos_nfd_write((unsigned)file,blank,sizeof(blank))!=sizeof(blank)) { goto fail; }
    }
    int64_t pixels=uos_mmap_fd(NULL,GUI_BYTES,UOS_READ|UOS_WRITE,UOS_MAP_SHARED,(unsigned)file,0);
    if (pixels<=0) { goto fail; }
    client->pixels=(void *)(uintptr_t)pixels;
    struct gui_message request={.version=GUI_VERSION,.op=GUI_OPEN};
    snprintf(request.text,sizeof(request.text),"%s",title);
    if (send(client,&request,(int)file) && accepted(client,GUI_OPEN,NULL)) { return true; }
fail:
    gui_close(client);return false;
}
bool gui_present(struct gui_client *client,struct ui_rect damage)
{
    const struct gui_message request={
        .version=GUI_VERSION,.op=GUI_PRESENT,.x=damage.x,.y=damage.y,.w=damage.w,.h=damage.h
    };
    return send(client,&request,-1) && accepted(client,GUI_PRESENT,NULL);
}
bool gui_next(struct gui_client *client,struct canvas_input *event,unsigned ms)
{
    if (client->event_count) {
        *event=client->events[client->event_head];
        client->event_head=(client->event_head+1)%(sizeof(client->events)/sizeof(*client->events));
        --client->event_count;return true;
    }
    struct gui_message message;
    if (!receive(client,&message,ms) || message.op!=GUI_INPUT) {
        int64_t now=uos_time_ms();
        if (now>=client->next_ping) {
            const struct gui_message ping={.version=GUI_VERSION,.op=GUI_PING};
            if (send(client,&ping,-1)) { client->next_ping=now+1000; }
        }
        return false;
    }
    *event=message.event;return true;
}
bool gui_clipboard(struct gui_client *client,char text[GUI_CLIPBOARD_BYTES],bool copy)
{
    struct gui_message request={.version=GUI_VERSION,.op=copy ? GUI_CLIPBOARD_SET : GUI_CLIPBOARD_GET};
    if (copy) { snprintf(request.text,sizeof(request.text),"%s",text); }
    return send(client,&request,-1) && accepted(client,request.op,copy ? NULL : text);
}
void gui_close(struct gui_client *client)
{
    if (client->socket>=0) {
        const struct gui_message request={.version=GUI_VERSION,.op=GUI_CLOSE};
        if (send(client,&request,-1)) { (void)accepted(client,GUI_CLOSE,NULL); }
        (void)uos_nfd_close((unsigned)client->socket);
    }
    if (client->pixels) { (void)uos_munmap(client->pixels,GUI_BYTES); }
    if (client->file>=0) { (void)uos_nfd_close((unsigned)client->file); }
    if (*client->path) { (void)uos_remove(client->path,0); }
    *client=(struct gui_client){.socket=-1,.file=-1};
}
void gui_text(uint16_t *pixels,unsigned x,unsigned y,const char *text,uint16_t ink)
{
    for (;*text && x+8<=GUI_WIDTH && y+8<=GUI_HEIGHT;++text,x+=8) {
        unsigned ch=(unsigned char)*text;
        if (ch<32 || ch>126) { ch='?'; }
        for (unsigned row=0;row<8;++row) {
            for (unsigned col=0;col<8;++col) {
                if (font[ch-32][row]&(1u<<col)) { pixels[(y+row)*GUI_WIDTH+x+col]=ink; }
            }
        }
    }
}

void gui_text_scaled(uint16_t *pixels,unsigned x,unsigned y,const char *text,uint16_t ink,unsigned height)
{
    ui_text565(pixels,GUI_WIDTH,GUI_HEIGHT,GUI_WIDTH,x,y,text,ink,height);
}

bool gui_file_dialog(struct gui_client *client,bool save,char path[256])
{
    char directory[256]="/data",name[256]="";
    unsigned index=0,buttons=0,focus=0;
    if (save && *path) {
        const char *slash=strrchr(path,'/');
        size_t prefix=slash ? (size_t)(slash-path) : 0;
        if (slash) {
            if (prefix) { memcpy(directory,path,prefix);directory[prefix]=0; }
            else { memcpy(directory,"/",2); }
        } else if (uos_getcwd(directory,sizeof(directory))<0) { return false; }
        strcpy(name,slash ? slash+1 : path);
    }
    for (;;) {
        struct uos_entry entry={0};
        bool listed=uos_readdir(directory,index,&entry)==1;
        memset(client->pixels,0,GUI_BYTES);
        gui_text_scaled(client->pixels,1,0,save ? "Save file" : "Open file",0xffff,8);
        gui_text_scaled(client->pixels,1,8,directory,0x9dff,8);
        gui_text_scaled(client->pixels,1,16,*name ? name : listed ? entry.name : "(empty)",0xffff,8);
        gui_text_scaled(client->pixels,1,24,"<  >   OK X",0xffe0,8);
        static const struct ui_rect targets[]={{0,16,64,8},{35,24,17,8},{52,24,12,8}};
        struct ui_rect focused=targets[focus];
        for (int x=focused.x;x<focused.x+focused.w;++x) {
            client->pixels[(focused.y+7)*GUI_WIDTH+x]=0xffe0;
        }
        if (!gui_present(client,(struct ui_rect){0,0,GUI_WIDTH,GUI_HEIGHT})) { return false; }
        for (;;) {
            struct canvas_input event;
            if (!gui_next(client,&event,250)) { continue; }
            int key=event.key;
            if (event.kind==CANVAS_POINTER) {
                bool pushed=(event.buttons&1) && !(buttons&1);
                buttons=event.buttons;
                if (!pushed) { continue; }
                if (event.y>=24) {
                    key=event.x<12 ? UOS_KEY_UP : event.x<25 ? UOS_KEY_DOWN : event.x<52 ? '\n' : 27;
                } else if (event.y>=16) { key='\n'; }
                else { continue; }
            }
            if (key==27 || key==CANVAS_CLOSE) { return false; }
            if (key=='\t') { focus=(focus+1)%3;break; }
            if ((key=='\n' || key=='\r') && focus==2 && event.kind==CANVAS_KEY) { return false; }
            if (key==UOS_KEY_UP || key==UOS_KEY_DOWN) {
                focus=0;
                if (key==UOS_KEY_UP && index) { --index; }
                if (key==UOS_KEY_DOWN && listed) {
                    struct uos_entry next;
                    if (uos_readdir(directory,index+1,&next)==1) { ++index; }
                }
                name[0]=0;
            } else if (key==UOS_KEY_LEFT) {
                char *slash=strrchr(directory,'/');
                slash[slash==directory ? 1 : 0]=0;
                index=0;name[0]=0;
            } else if (key=='\n' || key=='\r' || key==UOS_KEY_RIGHT) {
                char selected[256];
                const char *leaf=*name ? name : listed ? entry.name : "";
                if (!*leaf || !strcmp(leaf,".") || !strcmp(leaf,"..") || strchr(leaf,'/')) { continue; }
                int length=snprintf(selected,sizeof(selected),"%s%s%s",directory,
                    directory[1] ? "/" : "",leaf);
                if (length<0 || (size_t)length>=sizeof(selected)) { continue; }
                if (!*name && entry.type==UOS_DIRECTORY) {
                    strcpy(directory,selected);index=0;
                } else if (key!=UOS_KEY_RIGHT) { strcpy(path,selected);return true; }
            } else if (save) {
                size_t size=strlen(name);
                if ((key==8 || key==127) && size) { name[size-1]=0; }
                else if (key>=32 && key<=126 && key!='/' && size+1<sizeof(name)) {
                    name[size]=(char)key;name[size+1]=0;
                }
            }
            break;
        }
    }
}
