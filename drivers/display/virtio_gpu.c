#include "virtio_gpu.h"
#include "media.h"
#include <string.h>

_Static_assert(
    sizeof(struct virtio_gpu_get_edid) == 32 && sizeof(struct virtio_gpu_resp_edid) == 1056,
    "VirtIO GPU EDID wire layout");
_Static_assert(sizeof(struct virtio_gpu_update_cursor) == 56, "VirtIO GPU cursor wire layout");

void virtio_gpu_encode_cursor(
    struct virtio_gpu_update_cursor *out, bool move, unsigned scanout, unsigned x, unsigned y, unsigned resource)
{
    *out = (struct virtio_gpu_update_cursor){
        .hdr = {.type = move ? VIRTIO_GPU_CMD_MOVE_CURSOR : VIRTIO_GPU_CMD_UPDATE_CURSOR},
        .scanout_id = scanout,
        .x = x,
        .y = y,
        .resource_id = move ? 0 : resource};
}

bool virtio_gpu_parse_edid(const struct virtio_gpu_resp_edid *resp, struct hdmi_edid_info *info)
{
    if (!resp || !info || resp->hdr.type != VIRTIO_GPU_RESP_OK_EDID || resp->size < 128 ||
        resp->size > sizeof(resp->edid) || resp->size % 128) {
        return false;
    }
    /* QEMU returns the full 1024-byte transport buffer. The base EDID
     * declares the actual extension count, independently of that padding. */
    size_t declared = ((size_t)resp->edid[126] + 1) * 128;
    return declared <= resp->size && media_edid_parse(resp->edid, declared, info);
}

void virtio_gpu_encode_create_2d(
    struct virtio_gpu_resource_create_2d *out, uint32_t resource_id, uint32_t format, uint32_t width, uint32_t height)
{
    if (!out) { return; }
    *out = (struct virtio_gpu_resource_create_2d){
        .hdr = {.type = VIRTIO_GPU_CMD_RESOURCE_CREATE_2D},
        .resource_id = resource_id,
        .format = format,
        .width = width,
        .height = height};
}

void virtio_gpu_encode_attach_single(
    struct virtio_gpu_attach_single *out, uint32_t resource_id, uint64_t addr, uint32_t length)
{
    if (!out) { return; }
    *out = (struct virtio_gpu_attach_single){
        .req = {.hdr = {.type = VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING}, .resource_id = resource_id, .nr_entries = 1u},
        .entry = {.addr = addr, .length = length}};
}

void virtio_gpu_encode_set_scanout(
    struct virtio_gpu_set_scanout *out, uint32_t scanout_id, uint32_t resource_id, uint32_t width, uint32_t height)
{
    if (!out) { return; }
    *out = (struct virtio_gpu_set_scanout){
        .hdr = {.type = VIRTIO_GPU_CMD_SET_SCANOUT},
        .r = {.width = width, .height = height},
        .scanout_id = scanout_id,
        .resource_id = resource_id};
}

void virtio_gpu_encode_transfer_2d(
    struct virtio_gpu_transfer_to_host_2d *out, uint32_t resource_id, uint32_t width, uint32_t height)
{
    if (!out) { return; }
    *out = (struct virtio_gpu_transfer_to_host_2d){
        .hdr = {.type = VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D},
        .r = {.width = width, .height = height},
        .resource_id = resource_id};
}

void virtio_gpu_encode_flush(
    struct virtio_gpu_resource_flush *out, uint32_t resource_id, uint32_t width, uint32_t height)
{
    if (!out) { return; }
    *out = (struct virtio_gpu_resource_flush){
        .hdr = {.type = VIRTIO_GPU_CMD_RESOURCE_FLUSH},
        .r = {.width = width, .height = height},
        .resource_id = resource_id};
}

bool virtio_gpu_scanout_at(
    const struct virtio_gpu_resp_display_info *resp, unsigned index, struct virtio_gpu_scanout_summary *out)
{
    if (!resp || !out || resp->hdr.type != VIRTIO_GPU_RESP_OK_DISPLAY_INFO || index >= VIRTIO_GPU_MAX_SCANOUTS) {
        return false;
    }
    const struct virtio_gpu_display_one *mode = &resp->pmodes[index];
    *out = (struct virtio_gpu_scanout_summary){
        .valid = true,
        .scanout_id = index,
        .width = mode->r.width,
        .height = mode->r.height,
        .enabled = mode->enabled != 0};
    return true;
}

bool virtio_gpu_parse_display_info(
    const struct virtio_gpu_resp_display_info *resp, struct virtio_gpu_scanout_summary *out)
{
    if (!resp || !out || resp->hdr.type != VIRTIO_GPU_RESP_OK_DISPLAY_INFO) { return false; }
    for (uint32_t i = 0; i < VIRTIO_GPU_MAX_SCANOUTS; ++i) {
        const struct virtio_gpu_display_one *pm = &resp->pmodes[i];
        if (pm->enabled && pm->r.width && pm->r.height) { return virtio_gpu_scanout_at(resp, i, out); }
    }
    return virtio_gpu_scanout_at(resp, 0, out);
}

#if !__STDC_HOSTED__ && !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
#include "console.h"
#include "cpu.h"
#include "memory.h"
#include "mmu.h"
#include "resources.h"
#include "virtio_mmio.h"
#include "framebuffer.h"
#include "fb_desktop.h"
#include "app_args.h"
#include "qemu_peripherals.h"

static bool same(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

static bool
gpu_ctrl(struct virtio_mmio *dev, const void *req, size_t req_len, void *resp, size_t resp_len, uint32_t expected_type)
{
    if (!dev || !dev->queues || !req || !resp || req_len > VIRTIO_BUFFER_SIZE || resp_len > VIRTIO_BUFFER_SIZE ||
        resp_len < sizeof(struct virtio_gpu_ctrl_hdr)) {
        return false;
    }
    struct virtio_queue *q = &dev->queues[0];
    /* A timed-out control request can still own both descriptors. Reset
     * the device before reusing them if it never completes. */
    if (q->used.index != q->available.index) { return false; }
    memcpy(q->buffers[0], req, req_len);
    memset(q->buffers[1], 0, resp_len);
    q->descriptors[0] = (struct virtio_descriptor){
        .address = (uint64_t)(uintptr_t)q->buffers[0], .length = (uint32_t)req_len, .flags = 1u, .next = 1u};
    q->descriptors[1] = (struct virtio_descriptor){
        .address = (uint64_t)(uintptr_t)q->buffers[1], .length = (uint32_t)resp_len, .flags = 2u, .next = 0u};
    uint16_t prev_used = q->used.index;
    uint16_t avail_idx = q->available.index;
    q->available.ring[avail_idx % VIRTIO_QUEUE_SIZE] = 0u;
    virtio_barrier();
    q->available.index = (uint16_t)(avail_idx + 1u);
    virtio_barrier();
    virtio_mmio_write(dev->base, VMMIO_NOTIFY, 0u);

    uint64_t start = timer_ticks(), limit = timer_frequency() * 2u;
    while (q->used.index == prev_used) {
        if (timer_ticks() - start >= limit) { return false; }
    }
    virtio_barrier();
    virtio_mmio_ack(dev->base);
    unsigned used = prev_used % VIRTIO_QUEUE_SIZE;
    if ((uint16_t)(q->used.index - prev_used) != 1 || q->used.ring[used].id || q->used.ring[used].length != resp_len) {
        return false;
    }
    memcpy(resp, q->buffers[1], resp_len);
    const struct virtio_gpu_ctrl_hdr *hdr = (const struct virtio_gpu_ctrl_hdr *)resp;
    return hdr->type == expected_type;
}

static bool gpu_nodata(struct virtio_mmio *dev, const void *req, size_t req_len)
{
    struct virtio_gpu_ctrl_hdr resp = {0};
    return gpu_ctrl(dev, req, req_len, &resp, sizeof(resp), VIRTIO_GPU_RESP_OK_NODATA);
}

static unsigned scanout_count(const struct virtio_mmio *dev)
{
    unsigned count = virtio_mmio_read(dev->base, VMMIO_CONFIG + 8);
    return count <= VIRTIO_GPU_MAX_SCANOUTS ? count : VIRTIO_GPU_MAX_SCANOUTS;
}

static void gpu_outputs(struct virtio_mmio *dev, const struct virtio_gpu_resp_display_info *response)
{
    unsigned count = scanout_count(dev);
    console_write("GPU outputs=");
    console_u64(count);
    console_write(dev->features & VIRTIO_GPU_F_EDID ? " edid=yes\n" : " edid=no\n");
    for (unsigned i = 0; i < count; ++i) {
        struct virtio_gpu_scanout_summary info;
        if (!virtio_gpu_scanout_at(response, i, &info)) { return; }
        console_write("GPU output=");
        console_u64(i);
        console_write(info.enabled ? " enabled=yes size=" : " enabled=no size=");
        console_u64(info.width);
        console_write("x");
        console_u64(info.height);
        if (dev->features & VIRTIO_GPU_F_EDID) {
            struct virtio_gpu_get_edid request = {.hdr = {.type = VIRTIO_GPU_CMD_GET_EDID}, .scanout = i};
            struct virtio_gpu_resp_edid edid = {0};
            struct hdmi_edid_info modes;
            bool valid = gpu_ctrl(dev, &request, sizeof(request), &edid, sizeof(edid), VIRTIO_GPU_RESP_OK_EDID) &&
                virtio_gpu_parse_edid(&edid, &modes);
            console_write(valid ? " edid=valid modes=" : " edid=unavailable modes=");
            console_u64(valid ? modes.count : 0);
            console_write(" bytes=");
            console_u64(edid.size);
            console_write(" version=");
            console_u64(edid.edid[18]);
            console_write(".");
            console_u64(edid.edid[19]);
            console_write(" extensions=");
            console_u64(edid.edid[126]);
        }
        console_write("\n");
    }
}

static struct {
    struct virtio_mmio dev;
    struct fb_mode mode;
    unsigned pages, ticket, scanout, scanout_mask, connected_mask;
    uint64_t frames;
    uint64_t cursor_updates, cursor_moves;
    unsigned cursor_head, cursor_x, cursor_y;
    bool cursor_ready, cursor_visible;
    bool active, failed, disconnected;
} display;
enum { GPU_AUTO_SCANOUT = VIRTIO_GPU_MAX_SCANOUTS, GPU_SPAN_SCANOUTS = VIRTIO_GPU_MAX_SCANOUTS + 1 };
enum { CURSOR_RESOURCE = 2, CURSOR_BYTES = VIRTIO_GPU_CURSOR_SIZE * VIRTIO_GPU_CURSOR_SIZE * 4 };

static bool cursor_submit(bool move, unsigned head, unsigned x, unsigned y, unsigned resource)
{
    struct virtio_queue *q = &display.dev.queues[1];
    uint16_t previous = q->used.index;
    if (previous != q->available.index) { return false; }
    struct virtio_gpu_update_cursor request;
    virtio_gpu_encode_cursor(&request, move, head, x, y, resource);
    memcpy(q->buffers[0], &request, sizeof(request));
    virtio_mmio_submit(&display.dev, 1, 0, sizeof(request), false);
    virtio_barrier();
    virtio_mmio_write(display.dev.base, VMMIO_NOTIFY, 1);
    uint64_t start = timer_ticks(), limit = timer_frequency() / 10 + 1;
    while (q->used.index == previous) {
        if (timer_ticks() - start >= limit) { return false; }
    }
    unsigned bytes;
    if (virtio_queue_pop(q, &previous, &bytes) != 0 || bytes) { return false; }
    if (move) {
        ++display.cursor_moves;
    } else {
        ++display.cursor_updates;
    }
    return true;
}

static bool cursor_create(uint64_t base)
{
    uint32_t *pixels = (void *)(uintptr_t)base;
    memset(pixels, 0, CURSOR_BYTES);
    for (unsigned y = 0; y < 16; ++y) {
        unsigned width = y < 11 ? 1 + y / 2 : (y < 14 ? 5 : 2);
        for (unsigned x = 1; x <= width + 1; ++x) { pixels[(y + 1) * VIRTIO_GPU_CURSOR_SIZE + x] = 0xd0000000; }
    }
    for (unsigned y = 0; y < 16; ++y) {
        unsigned width = y < 11 ? 1 + y / 2 : (y < 14 ? 5 : 2);
        for (unsigned x = 0; x < width; ++x) { pixels[y * VIRTIO_GPU_CURSOR_SIZE + x] = 0xffffffff; }
    }
    struct virtio_gpu_resource_create_2d create;
    struct virtio_gpu_attach_single attach;
    struct virtio_gpu_transfer_to_host_2d transfer;
    virtio_gpu_encode_create_2d(
        &create, CURSOR_RESOURCE, VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM, VIRTIO_GPU_CURSOR_SIZE, VIRTIO_GPU_CURSOR_SIZE);
    virtio_gpu_encode_attach_single(&attach, CURSOR_RESOURCE, base, CURSOR_BYTES);
    virtio_gpu_encode_transfer_2d(&transfer, CURSOR_RESOURCE, VIRTIO_GPU_CURSOR_SIZE, VIRTIO_GPU_CURSOR_SIZE);
    return gpu_nodata(&display.dev, &create, sizeof(create)) && gpu_nodata(&display.dev, &attach, sizeof(attach)) &&
        gpu_nodata(&display.dev, &transfer, sizeof(transfer));
}

bool virtio_gpu_cursor(unsigned x, unsigned y, bool visible)
{
    if (!display.active || display.failed || !display.cursor_ready) { return false; }
    unsigned width = display.scanout_mask == 3 ? display.mode.width / 2 : display.mode.width;
    unsigned head = display.scanout_mask == 3 ? x / width : display.scanout;
    visible = visible && x < display.mode.width && y < display.mode.height && (display.connected_mask & (1u << head));
    if (display.cursor_visible && (!visible || head != display.cursor_head)) {
        if (!cursor_submit(false, display.cursor_head, display.cursor_x, display.cursor_y, 0)) { goto fail; }
        display.cursor_visible = false;
    }
    if (!visible) { return true; }
    x %= width;
    if (!display.cursor_visible || x != display.cursor_x || y != display.cursor_y) {
        bool move = display.cursor_visible;
        if (!cursor_submit(move, head, x, y, CURSOR_RESOURCE)) { goto fail; }
        display.cursor_head = head;
        display.cursor_x = x;
        display.cursor_y = y;
        display.cursor_visible = true;
    }
    return true;
fail:
    display.cursor_ready = false;
    console_write("GPU cursor queue failed; desktop software cursor available.\n");
    return false;
}

static bool display_bind(unsigned index)
{
    bool span = display.scanout_mask == 3;
    unsigned width = span ? display.mode.width / 2 : display.mode.width;
    struct virtio_gpu_set_scanout scan;
    virtio_gpu_encode_set_scanout(&scan, index, 1, width, display.mode.height);
    if (span) { scan.r.x = index * width; }
    return gpu_nodata(&display.dev, &scan, sizeof(scan));
}

/* Reset the device before returning DMA memory, including error paths. */
static bool display_stop(void)
{
    if (!framebuffer_external_mode(NULL)) { return false; }
    display.active = false;
    if (!virtio_mmio_release(&display.dev)) { return false; }
    if (display.ticket && !resource_release(display.ticket)) { return false; }
    display.ticket = 0;
    if (display.pages && !page_free_run(display.mode.base, display.pages)) { return false; }
    memset(&display, 0, sizeof(display));
    return true;
}

static bool display_start(unsigned width, unsigned height, unsigned requested)
{
    if (display.dev.base || display.pages || !mmu_enabled() || !timer_frequency()) { return false; }
    bool span = requested == GPU_SPAN_SCANOUTS;
    if (span) { width *= 2; }
    /* The framebuffer needs most of the 128-page DMA pool as one run. Take
     * it before the device's queues: those can land mid-pool and leave two
     * 64-page halves, too short for 320x240 (75 pages). */
    unsigned bytes = width * height * 4, fb_pages = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;
    unsigned pages = fb_pages + CURSOR_BYTES / PAGE_SIZE;
    uint64_t base;
    bool allocated = span ? page_alloc_run(pages, &base)
                          : page_pool_alloc(PAGE_POOL_DMA, pages, (struct memory_range){0, PMM_ADDRESS_LIMIT}, &base);
    if (!allocated) { return false; }
    display.mode = (struct fb_mode){base, bytes, width, height, width * 4, FB_XRGB8888};
    display.pages = pages;
    if (!virtio_mmio_attach(&display.dev, VIRTIO_GPU_DEVICE_ID, 2, 0, VIRTIO_GPU_F_EDID, "desktop-gpu")) { goto fail; }
    struct virtio_gpu_ctrl_hdr request = {.type = VIRTIO_GPU_CMD_GET_DISPLAY_INFO};
    struct virtio_gpu_resp_display_info response = {0};
    struct virtio_gpu_scanout_summary info = {0};
    if (!gpu_ctrl(
            &display.dev, &request, sizeof(request), &response, sizeof(response), VIRTIO_GPU_RESP_OK_DISPLAY_INFO) ||
        !virtio_gpu_parse_display_info(&response, &info)) {
        goto fail;
    }
    if (span && scanout_count(&display.dev) < 2) { goto fail; }
    if (!span && requested != GPU_AUTO_SCANOUT &&
        (requested >= scanout_count(&display.dev) || !virtio_gpu_scanout_at(&response, requested, &info))) {
        goto fail;
    }
    const struct resource_range range = {RESOURCE_DMA_MEMORY, 0, base, (uint64_t)pages * PAGE_SIZE};
    display.ticket = mmu_dma_buffer(base, pages * PAGE_SIZE) ? resource_acquire("desktop-gpu-fb", &range, 1) : 0;
    if (!display.ticket) { goto fail; }
    memset((void *)(uintptr_t)base, 0, bytes);
    struct virtio_gpu_resource_create_2d create;
    struct virtio_gpu_attach_single attach;
    virtio_gpu_encode_create_2d(&create, 1, VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM, width, height);
    virtio_gpu_encode_attach_single(&attach, 1, base, bytes);
    display.scanout = span ? 0 : info.scanout_id;
    display.scanout_mask = span ? 3 : 1u << display.scanout;
    if (!gpu_nodata(&display.dev, &create, sizeof(create)) || !gpu_nodata(&display.dev, &attach, sizeof(attach))) {
        goto fail;
    }
    for (unsigned i = 0; i < VIRTIO_GPU_MAX_SCANOUTS; ++i) {
        if ((display.scanout_mask & (1u << i)) && !display_bind(i)) { goto fail; }
    }
    if (!framebuffer_external_mode(&display.mode)) { goto fail; }
    display.connected_mask = display.scanout_mask;
    display.cursor_ready = cursor_create(base + (uint64_t)fb_pages * PAGE_SIZE);
    display.active = true;
    return true;
fail:
    (void)display_stop();
    return false;
}

void virtio_gpu_present(void)
{
    if (!display.active || display.failed || display.disconnected) { return; }
    struct virtio_gpu_transfer_to_host_2d transfer;
    struct virtio_gpu_resource_flush flush;
    virtio_gpu_encode_transfer_2d(&transfer, 1, display.mode.width, display.mode.height);
    virtio_gpu_encode_flush(&flush, 1, display.mode.width, display.mode.height);
    if (gpu_nodata(&display.dev, &transfer, sizeof(transfer)) && gpu_nodata(&display.dev, &flush, sizeof(flush))) {
        ++display.frames;
    } else {
        display.failed = true;
        console_write("GPU presentation failed; serial console available.\n");
    }
}

void virtio_gpu_service(void)
{
    if (!display.active || display.failed || !(virtio_mmio_read(display.dev.base, VMMIO_CONFIG) & 1)) { return; }
    struct virtio_gpu_ctrl_hdr request = {.type = VIRTIO_GPU_CMD_GET_DISPLAY_INFO};
    struct virtio_gpu_resp_display_info response = {0};
    if (!gpu_ctrl(
            &display.dev, &request, sizeof(request), &response, sizeof(response), VIRTIO_GPU_RESP_OK_DISPLAY_INFO)) {
        display.failed = true;
        console_write("GPU display event failed; serial console available.\n");
        return;
    }
    virtio_mmio_write(display.dev.base, VMMIO_CONFIG + 4, 1);
    gpu_outputs(&display.dev, &response);
    unsigned connected = 0;
    for (unsigned i = 0; i < VIRTIO_GPU_MAX_SCANOUTS; ++i) {
        if ((display.scanout_mask & (1u << i)) && response.pmodes[i].enabled) { connected |= 1u << i; }
    }
    unsigned restored = connected & ~display.connected_mask;
    for (unsigned i = 0; i < VIRTIO_GPU_MAX_SCANOUTS; ++i) {
        if ((restored & (1u << i)) && !display_bind(i)) {
            display.failed = true;
            return;
        }
    }
    display.connected_mask = connected;
    if (!connected && !display.disconnected) { console_write("GPU scanout disconnected; serial console available.\n"); }
    display.disconnected = !connected;
    if (restored) {
        virtio_gpu_present();
        console_write("GPU scanout restored.\n");
    }
}

static void render_yuyv_pattern(uint8_t *yuyv, uint32_t w, uint32_t h, uint32_t *xrgb)
{
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; x += 2) {
            uint8_t *p = yuyv + ((size_t)y * w + x) * 2u;
            uint8_t luma0 = (uint8_t)(32u + ((x * 180u) / w));
            uint8_t luma1 = (uint8_t)(32u + (((x + 1u) * 180u) / w));
            uint8_t u = (uint8_t)(64u + ((y * 128u) / h));
            uint8_t v = (uint8_t)(192u - ((x * 128u) / w));
            p[0] = luma0;
            p[1] = u;
            p[2] = luma1;
            p[3] = v;
        }
    }
    (void)media_yuyv_to_xrgb8888(yuyv, (size_t)w * h * 2u, w, h, xrgb, (size_t)w * h);
}

static void run_gpu_info(void)
{
    if (!mmu_enabled() || !timer_frequency()) {
        console_write("VirtIO GPU probe requires MMU and timer.\n");
        return;
    }
    struct virtio_mmio dev = {0};
    struct virtio_mmio *device = display.active && !display.failed ? &display.dev : &dev;
    if (device == &dev && !virtio_mmio_attach(&dev, VIRTIO_GPU_DEVICE_ID, 1u, 0u, VIRTIO_GPU_F_EDID, "virtio-gpu")) {
        console_write("No VirtIO GPU MMIO device attached.\n");
        return;
    }
    struct virtio_gpu_ctrl_hdr req = {.type = VIRTIO_GPU_CMD_GET_DISPLAY_INFO};
    struct virtio_gpu_resp_display_info resp = {0};
    struct virtio_gpu_scanout_summary info = {0};
    bool ok = gpu_ctrl(device, &req, sizeof(req), &resp, sizeof(resp), VIRTIO_GPU_RESP_OK_DISPLAY_INFO) &&
        virtio_gpu_parse_display_info(&resp, &info);
    if (ok) { gpu_outputs(device, &resp); }
    uintptr_t base = device->base;
    bool released = device != &dev || virtio_mmio_release(&dev);
    if (ok && released) {
        console_write("VirtIO GPU ready base=");
        console_hex(base);
        console_write(" scanout=");
        console_u64(info.scanout_id);
        console_write(" ");
        console_u64(info.width);
        console_write("x");
        console_u64(info.height);
        console_write(info.enabled ? " enabled\n" : " disabled\n");
    } else {
        console_write("VirtIO GPU GET_DISPLAY_INFO or release failed.\n");
    }
}

static void run_gpu_test(void)
{
    if (!mmu_enabled() || !timer_frequency()) {
        console_write("VirtIO GPU test requires MMU and timer.\n");
        return;
    }
    struct virtio_mmio dev = {0};
    if (!virtio_mmio_attach(&dev, VIRTIO_GPU_DEVICE_ID, 1u, 0u, 0u, "virtio-gpu")) {
        console_write("VirtIO GPU device unavailable.\n");
        return;
    }
    struct virtio_gpu_ctrl_hdr req_info = {.type = VIRTIO_GPU_CMD_GET_DISPLAY_INFO};
    struct virtio_gpu_resp_display_info resp_info = {0};
    struct virtio_gpu_scanout_summary info = {0};
    if (!gpu_ctrl(&dev, &req_info, sizeof(req_info), &resp_info, sizeof(resp_info), VIRTIO_GPU_RESP_OK_DISPLAY_INFO) ||
        !virtio_gpu_parse_display_info(&resp_info, &info)) {
        (void)virtio_mmio_release(&dev);
        console_write("FAIL: VirtIO GPU display info failed.\n");
        return;
    }
    uint32_t w = (info.enabled && info.width >= 64u && info.width < 320u) ? (info.width & ~1u) : 320u;
    uint32_t h = (info.enabled && info.height >= 64u && info.height < 240u) ? info.height : 240u;
    uint32_t fb_bytes = w * h * 4u;
    uint32_t yuyv_bytes = w * h * 2u;
    unsigned total_pages = (fb_bytes + yuyv_bytes + PAGE_SIZE - 1u) / PAGE_SIZE;

    uint64_t dma = 0;
    unsigned fb_ticket = 0;
    if (!page_pool_alloc(PAGE_POOL_DMA, total_pages, (struct memory_range){0, PMM_ADDRESS_LIMIT}, &dma)) {
        (void)virtio_mmio_release(&dev);
        console_write("FAIL: VirtIO GPU DMA backing allocation failed.\n");
        return;
    }
    const struct resource_range fb_claim = {RESOURCE_DMA_MEMORY, 0, dma, (uint64_t)total_pages * PAGE_SIZE};
    fb_ticket =
        mmu_dma_buffer(dma, (size_t)total_pages * PAGE_SIZE) ? resource_acquire("virtio-gpu-fb", &fb_claim, 1u) : 0u;
    if (!fb_ticket) {
        (void)page_free_run(dma, total_pages);
        (void)virtio_mmio_release(&dev);
        console_write("FAIL: VirtIO GPU DMA resource claim failed.\n");
        return;
    }

    uint32_t *xrgb = (uint32_t *)(uintptr_t)dma;
    uint8_t *yuyv = (uint8_t *)(uintptr_t)(dma + fb_bytes);
    render_yuyv_pattern(yuyv, w, h, xrgb);
    uint32_t hash = media_frame_fnv1a(xrgb, (size_t)w * h);
    virtio_barrier();

    struct virtio_gpu_resource_create_2d create_req;
    struct virtio_gpu_attach_single attach_req;
    struct virtio_gpu_transfer_to_host_2d xfer_req;
    struct virtio_gpu_set_scanout scan_req;
    struct virtio_gpu_resource_flush flush_req;
    struct virtio_gpu_ctrl_hdr detach_req = {.type = VIRTIO_GPU_CMD_RESOURCE_DETACH_BACKING};
    struct virtio_gpu_resource_unref unref_req = {.hdr = {.type = VIRTIO_GPU_CMD_RESOURCE_UNREF}, .resource_id = 1u};

    virtio_gpu_encode_create_2d(&create_req, 1u, VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM, w, h);
    virtio_gpu_encode_attach_single(&attach_req, 1u, dma, fb_bytes);
    virtio_gpu_encode_transfer_2d(&xfer_req, 1u, w, h);
    virtio_gpu_encode_set_scanout(&scan_req, info.scanout_id, 1u, w, h);
    virtio_gpu_encode_flush(&flush_req, 1u, w, h);

    bool ok = gpu_nodata(&dev, &create_req, sizeof(create_req)) && gpu_nodata(&dev, &attach_req, sizeof(attach_req)) &&
        gpu_nodata(&dev, &xfer_req, sizeof(xfer_req)) && gpu_nodata(&dev, &scan_req, sizeof(scan_req)) &&
        gpu_nodata(&dev, &flush_req, sizeof(flush_req));

    /* Cleanly restore scanout, unref resource, and release DMA/MMIO claims. */
    virtio_gpu_encode_set_scanout(&scan_req, info.scanout_id, 0u, 0u, 0u);
    struct virtio_gpu_resource_unref detach_pkt = {.hdr = detach_req, .resource_id = 1u};
    bool torn_down = ok && gpu_nodata(&dev, &scan_req, sizeof(scan_req)) &&
        gpu_nodata(&dev, &detach_pkt, sizeof(detach_pkt)) && gpu_nodata(&dev, &unref_req, sizeof(unref_req));
    bool free_ok = virtio_mmio_release(&dev) && resource_release(fb_ticket) && page_free_run(dma, total_pages);

    if (ok && torn_down && free_ok) {
        console_write("PASS: VirtIO GPU 2D scanout ");
        console_u64(w);
        console_write("x");
        console_u64(h);
        console_write(" frame_fnv1a=");
        console_hex(hash);
        console_write(" flushed and detached.\n");
    } else {
        console_write("FAIL: VirtIO GPU 2D scanout pipeline failed.\n");
    }
}

bool virtio_gpu_command(const char *line)
{
    if (same(line, "gpu display off")) {
        console_write(
            display_stop() ? "GPU display released.\n"
                           : "GPU display busy; stop desktop and framebuffer mirror first.\n");
        return true;
    }
    if (same(line, "gpu display status")) {
        console_write(display.active ? "GPU display active frames=" : "GPU display inactive frames=");
        console_u64(display.frames);
        console_write(display.failed ? " failed=yes" : " failed=no");
        console_write(display.disconnected ? " connected=no" : " connected=yes");
        console_write(" scanout=");
        console_u64(display.scanout);
        console_write(" mask=");
        console_u64(display.scanout_mask);
        console_write(display.cursor_ready ? " cursor=ready" : " cursor=software");
        console_write(" cursor_updates=");
        console_u64(display.cursor_updates);
        console_write(" cursor_moves=");
        console_u64(display.cursor_moves);
        console_write(" cursor_head=");
        console_u64(display.cursor_head);
        console_write(" cursor_x=");
        console_u64(display.cursor_x);
        console_write(" cursor_y=");
        console_u64(display.cursor_y);
        console_write(display.cursor_visible ? " cursor_visible=yes" : " cursor_visible=no");
        console_write("\n");
        return true;
    }
    const char *prefix = "gpu display ", *args = line;
    while (*prefix && *prefix == *args) {
        ++prefix;
        ++args;
    }
    if (!*prefix) {
        struct app_args parsed;
        unsigned width, height, output = GPU_AUTO_SCANOUT;
        if (!app_args_parse(args, &parsed) || (parsed.count != 2 && parsed.count != 3) ||
            !app_args_uint(parsed.bytes, 400, &width) ||
            !app_args_uint(parsed.bytes + parsed.offset[1], 256, &height) ||
            (parsed.count == 3 && !same(parsed.bytes + parsed.offset[2], "span") &&
             !app_args_uint(parsed.bytes + parsed.offset[2], VIRTIO_GPU_MAX_SCANOUTS - 1, &output)) ||
            !((width == 320 && height == 240) || (width == 400 && height == 256))) {
            console_write("Usage: gpu display 320 240 [output|span] | 400 256 [output|span] | off | status\n");
            return true;
        }
        if (parsed.count == 3 && same(parsed.bytes + parsed.offset[2], "span")) { output = GPU_SPAN_SCANOUTS; }
        unsigned previous_width = display.mode.width, previous_height = display.mode.height,
                 previous_output = display.scanout;
        if (display.scanout_mask == 3) {
            previous_width /= 2;
            previous_output = GPU_SPAN_SCANOUTS;
        }
        if (!display_stop()) {
            console_write("GPU display busy.\n");
            return true;
        }
        if (display_start(width, height, output)) {
            (void)qemu_input_start();
            console_write("GPU display mode active.\n");
        } else {
            bool restored = previous_width && display_start(previous_width, previous_height, previous_output);
            console_write(
                restored ? "GPU mode refused; previous mode restored.\n"
                         : "GPU mode unavailable; serial console available.\n");
        }
        return true;
    }
    if (same(line, "gpuinfo") || same(line, "gpu outputs")) {
        run_gpu_info();
        return true;
    }
    if (same(line, "gputest")) {
        run_gpu_test();
        return true;
    }
    return false;
}
#endif
