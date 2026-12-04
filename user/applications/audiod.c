#include "audio_stream.h"
#include "libc.h"
#include "text_io.h"
#include "wave.h"

enum { AUDIO_CHUNK=128 };
struct client { int fd;char path[64];int64_t opened; };
static void drop(struct client *client,struct audio_source *source)
{
    if (source->ring) { (void)uos_munmap(source->ring,AUDIO_SHARED_BYTES); }
    if (client->fd>=0) { (void)uos_nfd_close((unsigned)client->fd); }
    if (client->path[0]) { (void)uos_remove(client->path,false); }
    *source=(struct audio_source){0};*client=(struct client){.fd=-1};
}
static bool share(struct client *client,struct audio_source *source,unsigned slot,const struct audio_format *format)
{
    snprintf(client->path,sizeof(client->path),"/tmp/pcm-%llu-%u",(unsigned long long)uos_getpid(),slot);
    int64_t file=uos_nfd_open(client->path,UOS_READ|UOS_WRITE|UOS_CREATE|UOS_EXCL);
    if (file<0) { client->path[0]=0;return false; }
    unsigned char zeros[512]={0};
    bool ok=true;
    for (unsigned off=0;off<AUDIO_SHARED_BYTES && ok;off+=sizeof(zeros)) {
        ok=uos_nfd_write((unsigned)file,zeros,sizeof(zeros))==sizeof(zeros);
    }
    int64_t address=ok ? uos_mmap_fd(NULL,AUDIO_SHARED_BYTES,UOS_READ|UOS_WRITE,UOS_MAP_SHARED,(unsigned)file,0) : UOS_ERROR;
    if (address>=0) {
        source->ring=(struct audio_ring *)(uintptr_t)address;
        source->format=*format;
        unsigned char ack=1;
        struct uos_local_message message={.data=(uintptr_t)&ack,.bytes=1,.fd=(int32_t)file,.rights=UOS_READ|UOS_WRITE};
        ok=uos_sendmsg((unsigned)client->fd,&message)==1;
    } else { ok=false; }
    (void)uos_nfd_close((unsigned)file);
    return ok;
}
static bool finished(struct audio_source *source)
{
    return __atomic_load_n(&source->ring->consumed,__ATOMIC_ACQUIRE)==
           __atomic_load_n(&source->ring->produced,__ATOMIC_ACQUIRE);
}
static int serve(unsigned seconds)
{
    int64_t out=uos_nfd_open("/dev/audio",UOS_WRITE);
    int64_t listener=uos_socket(UOS_AF_UNIX,UOS_SOCK_STREAM,0);
    if (out<0 || listener<0 || uos_bind((unsigned)listener,AUDIO_SOCKET) || uos_listen((unsigned)listener,AUDIO_STREAMS)) {
        if (out>=0) { (void)uos_nfd_close((unsigned)out); }
        if (listener>=0) { (void)uos_nfd_close((unsigned)listener); }
        uos_puts("audiod: audio device or listener unavailable\n");return 1;
    }
    struct client clients[AUDIO_STREAMS];
    struct audio_source sources[AUDIO_STREAMS]={0};
    for (unsigned i=0;i<AUDIO_STREAMS;++i) { clients[i]=(struct client){.fd=-1}; }
    unsigned accepted=0,peak=0;
    unsigned blocks=0;
    bool pending=false,ok=true;
    int64_t start=0;
    unsigned generated=0;
    int16_t mix[AUDIO_BLOCK_FRAMES*2];
    int64_t deadline=seconds ? uos_time_ms()+(int64_t)seconds*1000 : INT64_MAX;
    uos_puts("audiod: ready\n");
    while (uos_time_ms()<deadline && ok) {
        unsigned live=0;
        for (unsigned i=0;i<AUDIO_STREAMS;++i) {
            if (clients[i].fd<0) {
                int64_t fd=uos_accept((unsigned)listener);
                if (fd<0) { continue; }
                clients[i]=(struct client){.fd=(int)fd,.opened=uos_time_ms()};
            }
            struct client *client=&clients[i];
            if (!sources[i].ring) {
                struct audio_format format;
                int64_t n=uos_nfd_read((unsigned)client->fd,&format,sizeof(format));
                if (n==UOS_EAGAIN && uos_time_ms()-client->opened<1500) { continue; }
                if (n!=sizeof(format) || !audio_format_valid(&format) || !share(client,&sources[i],i,&format)) {
                    drop(client,&sources[i]);continue;
                }
                ++accepted;
            }
            struct uos_poll_fd poll={.fd=client->fd,.events=UOS_EVENT_READ};
            if (uos_poll(&poll,1,0)>0 && (poll.revents&UOS_EVENT_HANGUP) && finished(&sources[i])) {
                drop(client,&sources[i]);continue;
            }
            ++live;
        }
        if (live>peak) { peak=live; }
        int64_t now=uos_time_us();
        if (!live && !pending) { start=0;generated=0; }
        else if (!start) { start=now+12000; }
        for (unsigned i=0;i<4 && (live || pending);++i) {
            if (!pending) {
                if (now<start+(int64_t)generated*AUDIO_BLOCK_FRAMES*1000000/PCM_RATE) { break; }
                audio_mix_block(sources,mix,AUDIO_BLOCK_FRAMES);pending=true;++generated;
            }
            int64_t n=uos_nfd_write((unsigned)out,mix,sizeof(mix));
            if (n==UOS_EAGAIN) { break; }
            if (n!=sizeof(mix)) { ok=false;break; }
            pending=false;++blocks;
        }
        if (uos_sleep_ms(2)<0) { ok=false; }
    }
    for (unsigned i=0;i<AUDIO_STREAMS;++i) { drop(&clients[i],&sources[i]); }
    (void)uos_nfd_close((unsigned)out);(void)uos_nfd_close((unsigned)listener);
    printf("audiod: clients=%u peak=%u blocks=%u\n",accepted,peak,blocks);
    return ok ? 0 : 1;
}
static int64_t client_open(const struct audio_format *format,struct audio_ring **ring)
{
    int64_t fd=uos_socket(UOS_AF_UNIX,UOS_SOCK_STREAM,0);
    if (fd<0) { return fd; }
    bool ok=!uos_connect((unsigned)fd,AUDIO_SOCKET) &&
        uos_nfd_write((unsigned)fd,format,sizeof(*format))==sizeof(*format);
    int64_t address=UOS_ERROR;
    if (ok) {
        struct uos_poll_fd poll={.fd=(int)fd,.events=UOS_EVENT_READ};
        unsigned char ack;
        struct uos_local_message reply={.data=(uintptr_t)&ack,.bytes=1,.fd=-1};
        if (uos_poll(&poll,1,3000)>0 && uos_recvmsg((unsigned)fd,&reply)==1 && reply.fd>=0) {
            if (ack==1 && reply.rights==(UOS_READ|UOS_WRITE)) {
                address=uos_mmap_fd(NULL,AUDIO_SHARED_BYTES,UOS_READ|UOS_WRITE,UOS_MAP_SHARED,(unsigned)reply.fd,0);
            }
            (void)uos_nfd_close((unsigned)reply.fd);
        }
    }
    if (address<0) { (void)uos_nfd_close((unsigned)fd);return address; }
    *ring=(struct audio_ring *)(uintptr_t)address;return fd;
}
static bool produce(struct audio_ring *ring,unsigned channels,const int16_t *samples,unsigned frames,int64_t limit)
{
    unsigned at=0;
    while (at<frames && uos_time_ms()<limit) {
        unsigned read=__atomic_load_n(&ring->consumed,__ATOMIC_ACQUIRE);
        unsigned write=__atomic_load_n(&ring->produced,__ATOMIC_RELAXED),used=write-read;
        if (used>AUDIO_RING_FRAMES) { return false; }
        unsigned count=AUDIO_RING_FRAMES-used;
        if (count>frames-at) { count=frames-at; }
        if (!count) { if (uos_sleep_ms(5)<0) { return false; }continue; }
        for (unsigned i=0;i<count;++i) {
            for (unsigned ch=0;ch<channels;++ch) {
                ring->samples[((write+i)%AUDIO_RING_FRAMES)*channels+ch]=samples[(at+i)*channels+ch];
            }
        }
        __atomic_store_n(&ring->produced,write+count,__ATOMIC_RELEASE);
        at+=count;
    }
    return at==frames;
}
static int play(uint32_t hz,uint32_t milliseconds,struct audio_format format,const char *path)
{
    int64_t file=path ? uos_open(path,UOS_READ) : UOS_ERROR;
    struct wave_info wave;
    uint32_t frames=0;
    if (path) {
        if (file<0 || !wave_scan(file,&wave,NULL,NULL) || uos_seek((uint64_t)file,wave.data_offset,UOS_SEEK_SET)<0) {
            if (file>=0) { (void)uos_close((uint64_t)file); }
            return 1;
        }
        format.rate=wave.rate;format.channels=wave.channels;frames=wave.frames;
    } else { frames=(uint32_t)((uint64_t)format.rate*milliseconds/1000); }
    struct audio_ring *ring=NULL;
    int64_t fd=audio_format_valid(&format) ? client_open(&format,&ring) : UOS_ERROR;
    bool ok=fd>=0;
    int64_t deadline=uos_time_ms()+2000+(int64_t)frames*1000/(format.rate ? format.rate : 1);
    uint32_t phase=0,step=format.rate ? (uint32_t)(((uint64_t)hz<<32)/format.rate) : 0;
    for (uint32_t at=0;ok && at<frames;) {
        int16_t block[AUDIO_CHUNK*2];
        unsigned n=frames-at<AUDIO_CHUNK ? frames-at : AUDIO_CHUNK;
        if (path) {
            uint8_t bytes[512];
            ok=wave_read_exact(file,bytes,n*wave.align);
            for (unsigned i=0;ok && i<n*format.channels;++i) {
                int sample=wave_sample(bytes+i*(wave.bits/8),wave.bits);
                block[i]=(int16_t)(wave.bits==8 ? sample*256 : sample);
            }
        } else {
            for (unsigned i=0;i<n;++i) {
                unsigned sample=phase>>16;phase+=step;
                block[i]=(int16_t)(2*(int)(sample<32768 ? sample : 65535-sample)-32768);
            }
        }
        if (ok) { ok=produce(ring,format.channels,block,n,deadline); }
        at+=n;
    }
    if (ring) {
        while (ok && !finished(&(struct audio_source){.ring=ring}) && uos_time_ms()<deadline) {
            if (uos_sleep_ms(5)<0) { ok=false; }
        }
        ok=ok && finished(&(struct audio_source){.ring=ring});
        (void)uos_munmap(ring,AUDIO_SHARED_BYTES);
    }
    if (fd>=0) { (void)uos_nfd_close((unsigned)fd); }
    if (file>=0) { (void)uos_close((uint64_t)file); }
    uos_puts(ok ? "audiod: stream drained\n" : "audiod: stream failed\n");
    return ok ? 0 : 1;
}
static bool number(unsigned index,unsigned maximum,unsigned *out)
{
    char value[12];
    return uos_arg(index,value,sizeof(value))>0 && text_count(value,maximum,out);
}
int app_main(void)
{
    char action[12],path[256];
    unsigned seconds=0,volume=70,hz,rate,duration;
    int64_t argc=uos_argc();
    if (argc>=2 && uos_arg(1,action,sizeof(action))>0) {
        if (text_equal(action,"serve") && (argc==2 || (argc==3 && number(2,300,&seconds) && seconds))) {
            return serve(seconds);
        }
        if (text_equal(action,"play") && (argc==3 || (argc==4 && number(3,100,&volume))) &&
            uos_arg(2,path,sizeof(path))>0) { return play(0,0,(struct audio_format){0,0,volume},path); }
        if (text_equal(action,"tone") && (argc==5 || (argc==6 && number(5,100,&volume))) &&
            number(2,20000,&hz) && hz && number(3,96000,&rate) && rate>=8000 && hz<rate/2 &&
            number(4,10000,&duration) && duration) { return play(hz,duration,(struct audio_format){rate,1,volume},NULL); }
    }
    uos_puts("Usage: audiod serve [SECONDS] | play FILE [VOLUME] | tone HZ RATE MS [VOLUME]\n");return 2;
}
