#include "audio_client.h"
#include "user.h"

static int64_t client_open(const struct audio_format *format, struct audio_ring **ring)
{
    int64_t fd = uos_socket(UOS_AF_UNIX, UOS_SOCK_STREAM, 0);
    if (fd < 0) { return fd; }
    bool ok = !uos_connect((unsigned)fd, AUDIO_SOCKET) &&
        uos_nfd_write((unsigned)fd, format, sizeof(*format)) == sizeof(*format);
    int64_t address = UOS_ERROR;
    if (ok) {
        struct uos_poll_fd poll = {.fd = (int)fd, .events = UOS_EVENT_READ};
        unsigned char ack;
        struct uos_local_message reply = {.data = (uintptr_t)&ack, .bytes = 1, .fd = -1};
        if (uos_poll(&poll, 1, 3000) > 0 && uos_recvmsg((unsigned)fd, &reply) == 1 && reply.fd >= 0) {
            if (ack == 1 && reply.rights == (UOS_READ | UOS_WRITE)) {
                address =
                    uos_mmap_fd(NULL, AUDIO_SHARED_BYTES, UOS_READ | UOS_WRITE, UOS_MAP_SHARED, (unsigned)reply.fd, 0);
            }
            (void)uos_nfd_close((unsigned)reply.fd);
        }
    }
    if (address < 0) {
        (void)uos_nfd_close((unsigned)fd);
        return address;
    }
    *ring = (struct audio_ring *)(uintptr_t)address;
    return fd;
}
static bool produce(struct audio_ring *ring, unsigned channels, const int16_t *samples, unsigned frames, int64_t limit)
{
    unsigned at = 0;
    while (at < frames && uos_time_ms() < limit) {
        unsigned read = __atomic_load_n(&ring->consumed, __ATOMIC_ACQUIRE);
        unsigned write = __atomic_load_n(&ring->produced, __ATOMIC_RELAXED), used = write - read;
        if (used > AUDIO_RING_FRAMES) { return false; }
        unsigned count = AUDIO_RING_FRAMES - used;
        if (count > frames - at) { count = frames - at; }
        if (!count) {
            if (uos_sleep_ms(5) < 0) { return false; }
            continue;
        }
        for (unsigned i = 0; i < count; ++i) {
            for (unsigned ch = 0; ch < channels; ++ch) {
                ring->samples[((write + i) % AUDIO_RING_FRAMES) * channels + ch] = samples[(at + i) * channels + ch];
            }
        }
        __atomic_store_n(&ring->produced, write + count, __ATOMIC_RELEASE);
        at += count;
    }
    return at == frames;
}
bool audio_client_open(struct audio_client *client, const struct audio_format *format, uint32_t frames)
{
    *client = (struct audio_client){.fd = -1};
    if (!audio_format_valid(format)) { return false; }
    client->fd = client_open(format, &client->ring);
    client->channels = format->channels;
    /* 2 s plus 5 %: a device that drains slightly slower than real time
     * (QEMU's virtio-sound, task 601) must not fail a long stream. */
    int64_t length = (int64_t)frames * 1000 / format->rate;
    client->deadline = uos_time_ms() + 2000 + length + length / 20;
    return client->fd >= 0;
}
bool audio_client_write(struct audio_client *client, const int16_t *data, unsigned frames)
{ return client->ring && produce(client->ring, client->channels, data, frames, client->deadline); }
bool audio_client_close(struct audio_client *client, bool drain)
{
    if (client->ring) {
        while (drain && uos_time_ms() < client->deadline &&
               __atomic_load_n(&client->ring->consumed, __ATOMIC_ACQUIRE) !=
                   __atomic_load_n(&client->ring->produced, __ATOMIC_ACQUIRE)) {
            if (uos_sleep_ms(5) < 0) { drain = false; }
        }
        drain = drain &&
            __atomic_load_n(&client->ring->consumed, __ATOMIC_ACQUIRE) ==
                __atomic_load_n(&client->ring->produced, __ATOMIC_ACQUIRE);
        (void)uos_munmap(client->ring, AUDIO_SHARED_BYTES);
    }
    if (client->fd >= 0) { (void)uos_nfd_close((unsigned)client->fd); }
    return drain;
}
