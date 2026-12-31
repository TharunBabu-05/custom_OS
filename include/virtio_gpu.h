#ifndef OUROS_VIRTIO_GPU_H
#define OUROS_VIRTIO_GPU_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    VIRTIO_GPU_DEVICE_ID = 16,
    VIRTIO_GPU_MAX_SCANOUTS = 16,
    VIRTIO_GPU_F_EDID = 1u << 1,
    VIRTIO_GPU_EDID_BYTES = 1024,
    VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM = 1,
    VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM = 2,
    VIRTIO_GPU_CMD_GET_DISPLAY_INFO = 0x0100,
    VIRTIO_GPU_CMD_RESOURCE_CREATE_2D = 0x0101,
    VIRTIO_GPU_CMD_RESOURCE_UNREF = 0x0102,
    VIRTIO_GPU_CMD_SET_SCANOUT = 0x0103,
    VIRTIO_GPU_CMD_RESOURCE_FLUSH = 0x0104,
    VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D = 0x0105,
    VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING = 0x0106,
    VIRTIO_GPU_CMD_RESOURCE_DETACH_BACKING = 0x0107,
    VIRTIO_GPU_CMD_GET_EDID = 0x010a,
    VIRTIO_GPU_CMD_UPDATE_CURSOR = 0x0300,
    VIRTIO_GPU_CMD_MOVE_CURSOR = 0x0301,
    VIRTIO_GPU_CURSOR_SIZE = 64,
    VIRTIO_GPU_RESP_OK_NODATA = 0x1100,
    VIRTIO_GPU_RESP_OK_DISPLAY_INFO = 0x1101,
    VIRTIO_GPU_RESP_OK_EDID = 0x1104
};

struct virtio_gpu_ctrl_hdr {
    uint32_t type;
    uint32_t flags;
    uint64_t fence_id;
    uint32_t ctx_id;
    uint32_t padding;
};

struct virtio_gpu_rect {
    uint32_t x, y, width, height;
};

struct virtio_gpu_update_cursor {
    struct virtio_gpu_ctrl_hdr hdr;
    uint32_t scanout_id, x, y, position_padding;
    uint32_t resource_id, hot_x, hot_y, padding;
};

void virtio_gpu_encode_cursor(
    struct virtio_gpu_update_cursor *, bool move, unsigned scanout, unsigned x, unsigned y, unsigned resource);

struct virtio_gpu_display_one {
    struct virtio_gpu_rect r;
    uint32_t enabled;
    uint32_t flags;
};

struct virtio_gpu_resp_display_info {
    struct virtio_gpu_ctrl_hdr hdr;
    struct virtio_gpu_display_one pmodes[VIRTIO_GPU_MAX_SCANOUTS];
};

struct virtio_gpu_get_edid {
    struct virtio_gpu_ctrl_hdr hdr;
    uint32_t scanout, padding;
};
struct virtio_gpu_resp_edid {
    struct virtio_gpu_ctrl_hdr hdr;
    uint32_t size, padding;
    unsigned char edid[VIRTIO_GPU_EDID_BYTES];
};
struct hdmi_edid_info;
bool virtio_gpu_parse_edid(const struct virtio_gpu_resp_edid *, struct hdmi_edid_info *);

struct virtio_gpu_resource_create_2d {
    struct virtio_gpu_ctrl_hdr hdr;
    uint32_t resource_id;
    uint32_t format;
    uint32_t width;
    uint32_t height;
};

struct virtio_gpu_resource_unref {
    struct virtio_gpu_ctrl_hdr hdr;
    uint32_t resource_id;
    uint32_t padding;
};

struct virtio_gpu_set_scanout {
    struct virtio_gpu_ctrl_hdr hdr;
    struct virtio_gpu_rect r;
    uint32_t scanout_id;
    uint32_t resource_id;
};

struct virtio_gpu_transfer_to_host_2d {
    struct virtio_gpu_ctrl_hdr hdr;
    struct virtio_gpu_rect r;
    uint64_t offset;
    uint32_t resource_id;
    uint32_t padding;
};

struct virtio_gpu_resource_flush {
    struct virtio_gpu_ctrl_hdr hdr;
    struct virtio_gpu_rect r;
    uint32_t resource_id;
    uint32_t padding;
};

struct virtio_gpu_mem_entry {
    uint64_t addr;
    uint32_t length;
    uint32_t padding;
};

struct virtio_gpu_resource_attach_backing {
    struct virtio_gpu_ctrl_hdr hdr;
    uint32_t resource_id;
    uint32_t nr_entries;
};

struct virtio_gpu_attach_single {
    struct virtio_gpu_resource_attach_backing req;
    struct virtio_gpu_mem_entry entry;
};

struct virtio_gpu_scanout_summary {
    bool valid;
    uint32_t scanout_id;
    uint32_t width;
    uint32_t height;
    bool enabled;
};
bool virtio_gpu_scanout_at(const struct virtio_gpu_resp_display_info *, unsigned, struct virtio_gpu_scanout_summary *);

void virtio_gpu_encode_create_2d(
    struct virtio_gpu_resource_create_2d *out, uint32_t resource_id, uint32_t format, uint32_t width, uint32_t height);
void virtio_gpu_encode_attach_single(
    struct virtio_gpu_attach_single *out, uint32_t resource_id, uint64_t addr, uint32_t length);
void virtio_gpu_encode_set_scanout(
    struct virtio_gpu_set_scanout *out, uint32_t scanout_id, uint32_t resource_id, uint32_t width, uint32_t height);
void virtio_gpu_encode_transfer_2d(
    struct virtio_gpu_transfer_to_host_2d *out, uint32_t resource_id, uint32_t width, uint32_t height);
void virtio_gpu_encode_flush(
    struct virtio_gpu_resource_flush *out, uint32_t resource_id, uint32_t width, uint32_t height);
bool virtio_gpu_parse_display_info(
    const struct virtio_gpu_resp_display_info *resp, struct virtio_gpu_scanout_summary *out);

#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
bool virtio_gpu_command(const char *line);
void virtio_gpu_present(void);
void virtio_gpu_service(void);
bool virtio_gpu_cursor(unsigned x, unsigned y, bool visible);
#endif

#endif
