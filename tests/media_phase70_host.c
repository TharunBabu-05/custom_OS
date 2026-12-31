#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "bcm2836_irq.h"
#include "media.h"
#include "input_axis.h"
#include "mmu.h"
#include "virtio_gpu.h"

static struct mmu_tables host_tables;

static void edid_checksum(unsigned char *block)
{
    unsigned sum = 0;
    for (unsigned i = 0; i < 127; ++i) { sum += block[i]; }
    block[127] = (unsigned char)(0u - sum);
}

static void test_edid(void)
{
    unsigned char edid[256] = {0, 255, 255, 255, 255, 255, 255, 0};
    edid[18] = 1;
    edid[19] = 4;
    edid[126] = 1;
    for (unsigned i = 38; i < 54; ++i) { edid[i] = 1; }
    unsigned char *cta = edid + 128;
    cta[0] = 2;
    cta[1] = 3;
    cta[2] = 11;
    cta[4] = 0x42;
    cta[5] = 16;
    cta[6] = 4;
    cta[7] = 0x23;
    cta[8] = 9;
    cta[9] = 4;
    cta[10] = 1;
    edid_checksum(edid);
    edid_checksum(cta);
    struct hdmi_edid_info info;
    assert(media_edid_parse(edid, sizeof(edid), &info));
    struct virtio_gpu_resp_edid response = {.hdr = {.type = VIRTIO_GPU_RESP_OK_EDID}, .size = sizeof(edid)};
    memcpy(response.edid, edid, sizeof(edid));
    assert(virtio_gpu_parse_edid(&response, &info));
    response.size = VIRTIO_GPU_EDID_BYTES;
    assert(virtio_gpu_parse_edid(&response, &info));
    response.size = 128;
    assert(!virtio_gpu_parse_edid(&response, &info));
    response.size = VIRTIO_GPU_EDID_BYTES + 1;
    assert(!virtio_gpu_parse_edid(&response, &info));
    response.size = sizeof(edid);
    response.edid[127] ^= 1;
    assert(!virtio_gpu_parse_edid(&response, &info));
    response.edid[127] ^= 1;
    response.hdr.type = VIRTIO_GPU_RESP_OK_NODATA;
    assert(!virtio_gpu_parse_edid(&response, &info));
    assert(
        info.count == 2 && info.modes[0].width == 1920 && info.modes[0].height == 1080 &&
        info.modes[0].refresh_hz == 60 && info.pcm_stereo_48k16);
    assert(!media_edid_parse(edid, 128, &info));
    cta[4] = 0x5f;
    edid_checksum(cta);
    assert(!media_edid_parse(edid, sizeof(edid), &info));
    cta[4] = 0x42;
    edid_checksum(cta);
    edid[127] ^= 1;
    assert(!media_edid_parse(edid, sizeof(edid), &info));
    puts("PASS: EDID mode and PCM capability enumeration, checksum and CTA bounds.");
}

static void test_uac1_and_pcm(void)
{
    /* Full-duplex UAC1 descriptor: AC (if 0), AS out (if 1 alt 1, 48kHz 2ch 16b),
     * AS in (if 2 alt 1, 44.1kHz 1ch 16b). */
    static const unsigned char
        duplex_cfg[] = {9, 2, 108,  0,    3,    1,    0,    0x80, 50, 9,    4, 0,  0, 0,    1,    1,    0,    0, 9,
                        4, 1, 0,    0,    1,    2,    0,    0,    9,  4,    1, 1,  1, 1,    2,    0,    0,    7, 0x24,
                        1, 1, 1,    1,    0,    11,   0x24, 2,    1,  2,    2, 16, 1, 0x80, 0xbb, 0x00, /* 48000 Hz */
                        9, 5, 0x01, 0x09, 0xc0, 0x00, 1,    0,    0,  9,    4, 2,  0, 0,    1,    2,    0,    0, 9,
                        4, 2, 1,    1,    1,    2,    0,    0,    7,  0x24, 1, 2,  1, 1,    0,    11,   0x24, 2, 1,
                        1, 2, 16,   1,    0x44, 0xac, 0x00, /* 44100 Hz */
                        9, 5, 0x82, 0x05, 0x60, 0x00, 1,    0,    0};
    struct media_uac1_info info = {0};
    assert(media_uac1_parse(duplex_cfg, sizeof(duplex_cfg), &info));
    assert(info.valid && info.has_playback && info.has_capture);
    assert(info.ac_interface == 0);
    assert(info.as_out_interface == 1 && info.out_endpoint == 0x01 && info.out_channels == 2);
    assert(info.out_bits == 16 && info.out_sample_rate == 48000 && info.out_max_packet == 192);
    assert(info.as_in_interface == 2 && info.in_endpoint == 0x82 && info.in_channels == 1);
    assert(info.in_bits == 16 && info.in_sample_rate == 44100 && info.in_max_packet == 96);
    int16_t samples[96] = {0x1234, -2};
    uint8_t packet[192];
    assert(info.out_alternate == 1 && media_uac1_packet(&info, samples, 48, packet, sizeof(packet)));
    assert(packet[0] == 0x34 && packet[1] == 0x12 && packet[2] == 0xfe && packet[3] == 0xff);
    assert(!media_uac1_packet(&info, samples, 47, packet, sizeof(packet)));

    /* Reject malformed/non-PCM UAC1 descriptors. */
    unsigned char bad[sizeof(duplex_cfg)];
    memcpy(bad, duplex_cfg, sizeof(bad));
    bad[41] = 2; /* Non-PCM wFormatTag on playback AS_GENERAL */
    assert(media_uac1_parse(bad, sizeof(bad), &info));
    assert(!info.has_playback && info.has_capture);
    assert(!media_uac1_parse(duplex_cfg, sizeof(duplex_cfg) - 1, &info));
    assert(!media_uac1_parse(NULL, 64, &info));

    enum { FRAMES = 4800 };
    int16_t pcm[FRAMES * 2];
    media_pcm_generate_tone(pcm, FRAMES, 48000, 440, 16000);
    struct media_pcm_stats st = {0};
    assert(media_pcm_analyze(pcm, FRAMES, &st));
    assert(st.non_silent && st.peak_left > 14000 && st.peak_right > 6000);
    assert(st.peak_right <= st.peak_left / 2 + 1);
    /* 440 Hz over 0.1 s = 44 cycles -> ~88 zero crossings */
    assert(st.zero_crossings_left >= 80 && st.zero_crossings_left <= 96);

    memset(pcm, 0, sizeof(pcm));
    assert(media_pcm_analyze(pcm, FRAMES, &st) && !st.non_silent && !st.energy_sum);
    assert(!media_pcm_analyze(pcm, 0, &st));
    int16_t stereo[2 * HDMI_PCM_BLOCK_FRAMES] = {32767, -32768};
    uint32_t words[2 * HDMI_PCM_BLOCK_FRAMES];
    assert(!media_hdmi_pcm_block(stereo, HDMI_PCM_BLOCK_FRAMES, 101, words, 2 * HDMI_PCM_BLOCK_FRAMES));
    assert(!media_hdmi_pcm_block(stereo, HDMI_PCM_BLOCK_FRAMES, 50, words, 1));
    assert(media_hdmi_pcm_block(stereo, HDMI_PCM_BLOCK_FRAMES, 50, words, 2 * HDMI_PCM_BLOCK_FRAMES));
    assert((words[0] & 15) == 8 && (words[1] & 15) == 4 && (words[2] & 15) == 2);
    assert(((words[0] >> 12) & 65535) == 16383 && ((words[1] >> 12) & 65535) == 49152);
    assert(words[2 * 25] & (1u << 30));
    for (unsigned i = 0; i < 2 * HDMI_PCM_BLOCK_FRAMES; ++i) {
        unsigned parity = 0;
        for (unsigned bit = 4; bit < 32; ++bit) { parity ^= (words[i] >> bit) & 1; }
        assert(!parity);
    }
    puts("PASS: UAC1 full-duplex descriptor parsing and PCM waveform/zero-crossing stats.");
}

static void test_video_conversion_and_gpu(void)
{
    /* YUYV white (Y=235,U=128,V=128) & near-black (Y=16,U=128,V=128) macro-pixel */
    const uint8_t yuyv[4] = {235, 128, 16, 128};
    uint32_t out[2] = {0};
    assert(media_yuyv_to_xrgb8888(yuyv, sizeof(yuyv), 2, 1, out, 2));
    assert((out[0] & 0x00ffffffu) == 0x00ffffffu);
    assert((out[1] & 0x00ffffffu) == 0x00000000u);
    assert(!media_yuyv_to_xrgb8888(yuyv, sizeof(yuyv), 3, 1, out, 2)); /* odd width */
    assert(!media_yuyv_to_xrgb8888(yuyv, 2, 2, 1, out, 2)); /* short input */

    const uint8_t rgb[6] = {0x11, 0x22, 0x33, 0xaa, 0xbb, 0xcc};
    assert(media_rgb888_to_xrgb8888(rgb, sizeof(rgb), 2, 1, out, 2));
    assert(out[0] == 0xff112233u && out[1] == 0xffaabbccu);
    assert(media_frame_fnv1a(out, 2) != 0);

    struct virtio_gpu_resource_create_2d create_req;
    struct virtio_gpu_attach_single attach_req;
    struct virtio_gpu_set_scanout scan_req;
    struct virtio_gpu_transfer_to_host_2d xfer_req;
    struct virtio_gpu_resource_flush flush_req;
    virtio_gpu_encode_create_2d(&create_req, 1, VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM, 320, 240);
    virtio_gpu_encode_attach_single(&attach_req, 1, 0x48000000ULL, 320u * 240u * 4u);
    virtio_gpu_encode_transfer_2d(&xfer_req, 1, 320, 240);
    virtio_gpu_encode_set_scanout(&scan_req, 0, 1, 320, 240);
    virtio_gpu_encode_flush(&flush_req, 1, 320, 240);

    assert(create_req.hdr.type == VIRTIO_GPU_CMD_RESOURCE_CREATE_2D && create_req.width == 320);
    assert(
        attach_req.req.hdr.type == VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING && attach_req.req.nr_entries == 1 &&
        attach_req.entry.addr == 0x48000000ULL);
    assert(scan_req.scanout_id == 0 && scan_req.resource_id == 1 && scan_req.r.height == 240);
    assert(
        xfer_req.hdr.type == VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D && flush_req.hdr.type == VIRTIO_GPU_CMD_RESOURCE_FLUSH);
    struct virtio_gpu_update_cursor cursor;
    virtio_gpu_encode_cursor(&cursor, false, 1, 83, 45, 2);
    assert(
        cursor.hdr.type == VIRTIO_GPU_CMD_UPDATE_CURSOR && cursor.scanout_id == 1 && cursor.resource_id == 2 &&
        cursor.x == 83 && cursor.y == 45 && !cursor.hot_x && !cursor.hot_y && !cursor.padding);
    virtio_gpu_encode_cursor(&cursor, true, 1, 84, 46, 2);
    assert(
        cursor.hdr.type == VIRTIO_GPU_CMD_MOVE_CURSOR && cursor.scanout_id == 1 && !cursor.resource_id &&
        cursor.x == 84 && cursor.y == 46);

    struct virtio_gpu_resp_display_info disp = {
        .hdr = {.type = VIRTIO_GPU_RESP_OK_DISPLAY_INFO},
        .pmodes = {[0] = {.r = {0, 0, 0, 0}, .enabled = 0}, [1] = {.r = {0, 0, 1280, 800}, .enabled = 1}}};
    struct virtio_gpu_scanout_summary summary = {0};
    assert(virtio_gpu_parse_display_info(&disp, &summary));
    assert(
        summary.valid && summary.enabled && summary.scanout_id == 1 && summary.width == 1280 && summary.height == 800);
    assert(virtio_gpu_scanout_at(&disp, 0, &summary) && !summary.enabled && summary.scanout_id == 0);
    assert(virtio_gpu_scanout_at(&disp, 1, &summary) && summary.enabled && summary.scanout_id == 1);
    assert(!virtio_gpu_scanout_at(&disp, VIRTIO_GPU_MAX_SCANOUTS, &summary));
    disp.hdr.type = 0x1200;
    assert(!virtio_gpu_parse_display_info(&disp, &summary));

    puts("PASS: YUYV/RGB888 conversion, clamping, and VirtIO GPU 2D command encoding/parsing.");
}

struct fake_local_regs {
    uint32_t words[64];
    bool corrupt_write;
};

static uint32_t fake_local_rd(void *ctx, unsigned offset)
{
    const struct fake_local_regs *r = ctx;
    return r->words[offset / 4u];
}

static void fake_local_wr(void *ctx, unsigned offset, uint32_t value)
{
    struct fake_local_regs *r = ctx;
    if (!r->corrupt_write) { r->words[offset / 4u] = value; }
}

static void test_bcm2836_irq_and_mmu(void)
{
    struct bcm2836_irq_description desc = {0};
    assert(!bcm2836_irq_discover("qemu_virt", NULL, 0, &desc));
    assert(!bcm2836_irq_discover("rpi5", NULL, 0, &desc));
    assert(bcm2836_irq_discover("rpi_zero2w", NULL, 0, &desc));
    assert(desc.base == BCM2836_LOCAL_BASE && desc.span == BCM2836_LOCAL_SPAN && desc.timer_irq == 30);

    struct fake_local_regs regs = {0};
    regs.words[BCM2836_CORE0_TIMER_IRQCNTL / 4u] = 0x55u;
    struct bcm2836_irq_state st = {0};
    const struct bcm2836_irq_io io = {&regs, fake_local_rd, fake_local_wr};
    assert(bcm2836_irq_init(&st, &desc, &io));
    assert((regs.words[BCM2836_CORE0_TIMER_IRQCNTL / 4u] & BCM2836_TIMER_IRQ_MASK) == 0u);
    assert(bcm2836_irq_timer_enable(&st, true));
    assert((regs.words[BCM2836_CORE0_TIMER_IRQCNTL / 4u] & BCM2836_CNTPNSIRQ_BIT) == BCM2836_CNTPNSIRQ_BIT);

    regs.words[BCM2836_CORE0_IRQ_PENDING / 4u] = BCM2836_CNTPNSIRQ_BIT;
    uint32_t pending = 0;
    assert(bcm2836_irq_pending(&st, &pending) && pending == BCM2836_CNTPNSIRQ_BIT);
    assert(bcm2836_irq_timer_enable(&st, false));
    assert((regs.words[BCM2836_CORE0_TIMER_IRQCNTL / 4u] & BCM2836_CNTPNSIRQ_BIT) == 0u);

    regs.corrupt_write = true;
    assert(!bcm2836_irq_timer_enable(&st, true));

    /* Verify MMU_BCM283X identity plan & descriptor tables without DTB. */
    struct memory_map map = {.ram = {{0, 0x1c000000ULL}}, .ram_count = 1, .ram_bytes = 0x1c000000ULL};
    struct mmu_layout layout = {
        .text_start = 0x80000,
        .text_end = 0xc0000,
        .rodata_end = 0xe0000,
        .tables = 0xf0000,
        .guard = 0x120000,
        .stack_bottom = 0x121000,
        .stack_top = 0x131000,
        .kernel_end = 0x131000,
        .dtb = 0,
        .dtb_bytes = 0};
    struct mmu_plan plan = {0};
    assert(mmu_plan_make(&map, MMU_BCM283X, &layout, &plan) == MMU_OK);
    assert(mmu_plan_range(&plan, 0x3f201000ULL, 0x1000, MMU_DEVICE)); /* PL011 UART0 */
    assert(mmu_plan_range(&plan, 0x3f300000ULL, 0x1000, MMU_DEVICE)); /* Arasan SDHCI */
    assert(mmu_plan_range(&plan, 0x40000000ULL, 0x1000, MMU_DEVICE)); /* BCM2836 local */
    assert(!mmu_plan_range(&plan, 0, 0x1000, MMU_RW)); /* Null guard unmapped */
    assert(mmu_tables_build(&host_tables, layout.tables, &plan) == MMU_OK && host_tables.ready);
    struct mmu_translation tr = {0};
    assert(mmu_lookup(&host_tables, 0x3f300000ULL, &tr) && tr.kind == MMU_DEVICE);
    assert(mmu_lookup(&host_tables, 0x40000040ULL, &tr) && tr.kind == MMU_DEVICE);
    puts("PASS: BCM2836 local IRQ controller and MMU_BCM283X identity device/RAM policy.");
}

static void test_touch(void)
{
    struct input_touch state = {0};
    state.slots[0] = (struct input_touch_contact){.x = 1000, .y = 2000, .active = true, .has_x = true};
    assert(!input_touch_frame(&state, 5).pointer);
    state.slots[0].has_y = true;
    struct input_gesture out = input_touch_frame(&state, 10);
    assert(out.pointer && !out.tap && out.x == 1000);
    state.slots[0].active = false;
    assert(input_touch_frame(&state, 30).tap);
    state.slots[0].active = true;
    (void)input_touch_frame(&state, 50);
    state.slots[0].x += 2000;
    (void)input_touch_frame(&state, 60);
    state.slots[0].active = false;
    assert(!input_touch_frame(&state, 70).tap);
    state.slots[0].active = true;
    state.slots[1] = (struct input_touch_contact){.x = 5000, .y = 2000, .active = true, .has_x = true, .has_y = true};
    (void)input_touch_frame(&state, 80);
    state.slots[0].y += 2048;
    state.slots[1].y += 2048;
    out = input_touch_frame(&state, 100);
    assert(out.wheel == -2 && !out.zoom && !out.tap);
    state.slots[1].x += 8192;
    assert(input_touch_frame(&state, 120).zoom == 1);
    state.slots[1].x -= 8192;
    assert(input_touch_frame(&state, 140).zoom == -1);
    state.slots[1].active = false;
    (void)input_touch_frame(&state, 160);
    state.slots[0].active = false;
    assert(!input_touch_frame(&state, 180).tap);
    puts("PASS: touch tap, movement cancellation, two-finger scroll and bidirectional pinch.");
}

int main(int argc, char **argv)
{
    assert(
        input_absolute(-100, -100, 100) == 0 && input_absolute(0, -100, 100) == 16383 &&
        input_absolute(200, -100, 100) == 32767 && input_absolute(0, INT32_MIN, INT32_MAX) == 16383);
    assert(input_relative(10, 20) == 30 && input_relative(32760, 20) == 32767 && input_relative(-32760, -20) == -32767);
    test_touch();
    test_edid();
    test_uac1_and_pcm();
    test_video_conversion_and_gpu();
    test_bcm2836_irq_and_mmu();
    if (argc > 1 && argv[1][0]) {
        FILE *f = fopen(argv[1], "rb");
        assert(f != NULL);
        static unsigned char dtb[0x200000];
        size_t n = fread(dtb, 1, sizeof(dtb), f);
        fclose(f);
        assert(n >= 40);
        struct media_dt_report rep = {0};
        assert(media_dt_inspect(dtb, n, &rep));
        assert(rep.total == 9 && rep.nodes[0].present && rep.nodes[6].enabled);
        printf("PASS: Pi 5 media DTB inventory checked (%u/%u nodes enabled).\n", rep.enabled_count, rep.total);
    }
    return 0;
}
