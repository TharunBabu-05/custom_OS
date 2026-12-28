#ifndef OUROS_VIRTIO_SND_H
#define OUROS_VIRTIO_SND_H
/* VirtIO sound (virtio 1.2, section 5.14) for QEMU's virtio-sound-device
 * (task 601): one 48 kHz stereo S16 output stream and one input stream.
 * The /dev/audio FIFOs in qemu_hda.c feed it through `audio select virtio`. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { VIRTIO_SND_PERIODS = 4, VIRTIO_SND_PERIOD_BYTES = 8176 };
/* Refill one output period from the FIFO; returns the bytes it provided. */
typedef unsigned (*virtio_snd_fill)(void *, unsigned char *, unsigned);
/* Accept one captured period. */
typedef void (*virtio_snd_capture)(void *, const unsigned char *, unsigned);

struct virtio_snd_stats {
    uint64_t periods, underruns, rx_periods, errors;
    uint32_t streams, output, input;
    bool streaming, capturing;
};

bool virtio_snd_present(void);
/* Attach, find the streams, set 48 kHz S16 stereo, prepare and start output. */
bool virtio_snd_start(virtio_snd_fill, void *);
bool virtio_snd_stop(void);
bool virtio_snd_capture_start(void);
bool virtio_snd_capture_stop(void);
/* Return played periods to the device (refilled) and captured ones to the FIFO. */
void virtio_snd_service(virtio_snd_fill, void *, virtio_snd_capture, void *);
void virtio_snd_stats(struct virtio_snd_stats *);
#endif
