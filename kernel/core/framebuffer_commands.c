#include "framebuffer.h"
#include "console.h"
#include "mmu.h"
#include "fb_desktop.h"
#include "virtio_gpu.h"
#include "cpu.h"

static struct fb_mode mode;
static struct fb_terminal terminals[4];
static unsigned focused;
#define terminal (terminals[focused])
static enum fb_result status;
static bool mirrored;
static bool ramfb;
static unsigned shadow_pages;
static struct fb_mode firmware_mode;
static enum fb_result firmware_status;
static bool external;
static bool pending;
static uint64_t next_present;
bool framebuffer_external_mode(const struct fb_mode *next)
{
    if (mirrored || shadow_pages || fb_desktop_active()) { return false; }
    if (next && (!fb_mode_valid(next) || !mmu_enabled() || !mmu_dma_buffer(next->base, next->size))) { return false; }
    if (next) {
        if (!external) {
            firmware_mode = mode;
            firmware_status = status;
        }
        mode = *next;
        status = FB_READY;
        external = true;
    } else if (external) {
        mode = firmware_mode;
        status = firmware_status;
        external = false;
    }
    return true;
}
void framebuffer_present(void)
{
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
    if (external) { virtio_gpu_present(); }
#endif
}
void framebuffer_service(void)
{
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
    if (external) { virtio_gpu_service(); }
#endif
    if (external && pending && timer_ticks() >= next_present) {
        pending = false;
        next_present = timer_ticks() + timer_frequency() / 30;
        framebuffer_present();
    }
}
bool framebuffer_device_mode(struct fb_mode *out)
{
    if (status != FB_READY || !mmu_enabled() || !mmu_dma_buffer(mode.base, (size_t)mode.size)) { return false; }
    *out = mode;
    return true;
}

void framebuffer_boot_init(const void *dtb, size_t bytes, struct memory_map *map)
{
#ifdef OUROS_PI5
    const bool pi5 = true;
#else
    const bool pi5 = false;
#endif
    status = fb_discover(dtb, bytes, &mode);
    if (status == FB_READY && !fb_claim(&mode, map, pi5)) { status = FB_MEMORY; }
#if !defined(OUROS_PI5) && !defined(OUROS_RPI_ZERO2W)
    if (status == FB_ABSENT && qemu_ramfb_init(dtb, bytes, map, &mode)) {
        ramfb = true;
        status = FB_READY;
    }
#endif
}
bool framebuffer_qemu_ramfb(void) { return ramfb; }

void framebuffer_console_putc(char c)
{
    if (fb_desktop_active()) {
        fb_desktop_output(4, c);
        return;
    }
    if (mirrored) {
        fb_terminal_putc(&terminal, c);
        pending = true;
    }
}

void framebuffer_console_vt_putc(unsigned vt, char c)
{
    if (fb_desktop_active()) {
        fb_desktop_output(vt, c);
        return;
    }
    if (mirrored && vt < 4 && terminals[vt].cells) {
        fb_terminal_putc(&terminals[vt], c);
        pending = true;
    }
}

void framebuffer_console_vt_clear(unsigned vt)
{
    if (fb_desktop_active()) {
        fb_desktop_clear(vt);
        return;
    }
    if (mirrored && vt < 4 && terminals[vt].cells) {
        fb_terminal_clear(&terminals[vt]);
        pending = true;
    }
}

void framebuffer_console_clear(void)
{
    if (fb_desktop_active()) {
        fb_desktop_clear(4);
        return;
    }
    if (mirrored) {
        fb_terminal_clear(&terminal);
        pending = true;
    }
}

void framebuffer_console_refresh(void)
{
    if (mirrored) {
        fb_terminal_repaint(&terminal);
        pending = true;
    }
}

bool framebuffer_console_size(unsigned *columns, unsigned *rows)
{
    if (fb_desktop_active()) { return fb_desktop_size(columns, rows); }
    if (!mirrored) { return false; }
    *columns = terminal.columns;
    *rows = terminal.rows;
    return true;
}

void framebuffer_console_clear_outputs(void)
{
    static const char sequence[] = "\033[2J\033[H";
    for (unsigned i = 0; i < sizeof(sequence) - 1; ++i) { uart_putc(sequence[i]); }
    framebuffer_console_clear();
}

static bool attach_shadow(struct fb_terminal *target, bool visible)
{
    size_t cells = fb_terminal_cells(&mode);
    unsigned pages = (unsigned)((cells * sizeof(fb_cell) + PAGE_SIZE - 1) / PAGE_SIZE);
    uint64_t backing = 0;
    /* Use write-back RAM when the cache profile provides it. The NC
     * profile can still keep the shadow in general RAM. */
    bool allocated = page_pool_range(PAGE_POOL_HEAP).size
        ? page_pool_alloc(PAGE_POOL_HEAP, pages, (struct memory_range){0, PMM_ADDRESS_LIMIT}, &backing)
        : page_alloc_run(pages, &backing);
    if (!allocated) {
        console_write("HDMI console unavailable: could not allocate the text shadow.\n");
        return false;
    }
    if (!fb_terminal_attach(target, &mode, (void *)(uintptr_t)mode.base, (void *)(uintptr_t)backing, cells)) {
        (void)page_free_run(backing, pages);
        return false;
    }
    shadow_pages = pages;
    if (!visible) { target->pixels = NULL; }
    fb_terminal_clear(target);
    return true;
}

bool framebuffer_console_start(void)
{
    if (mirrored) { return true; }
    if (shadow_pages || status != FB_READY || !mmu_dma_buffer(mode.base, (size_t)mode.size) || !mmu_enabled() ||
        !attach_shadow(&terminal, true)) {
        return false;
    }
    mirrored = true;
    pending = true;
    return true;
}

static bool release_shadow(struct fb_terminal *target)
{
    if (!target->cells) { return true; }
    uint64_t backing = (uintptr_t)target->cells;
    for (unsigned i = 0; i < shadow_pages; ++i) { (void)page_zero(backing + i * PAGE_SIZE); }
    if (!page_free_run(backing, shadow_pages)) {
        console_write("HDMI console shadow release failed.\n");
        return false;
    }
    *target = (struct fb_terminal){0};
    return true;
}

void framebuffer_console_vts_select(unsigned vt)
{
    if (fb_desktop_active()) {
        fb_desktop_focus(vt);
        return;
    }
    if (!mirrored || vt >= 4 || vt == focused || !terminals[vt].cells) { return; }
    terminal.pixels = NULL;
    focused = vt;
    terminal.pixels = (void *)(uintptr_t)mode.base;
    fb_terminal_repaint(&terminal);
    pending = true;
}

void framebuffer_console_vts_stop(void)
{
    if (fb_desktop_active()) { return; }
    framebuffer_console_vts_select(0);
    for (unsigned i = 1; i < 4; ++i) { (void)release_shadow(&terminals[i]); }
}

bool framebuffer_console_vts_start(void)
{
    if (fb_desktop_active()) { return true; }
    if (!mirrored) { return true; }
    for (unsigned i = 1; i < 4; ++i) {
        if (!attach_shadow(&terminals[i], false)) {
            framebuffer_console_vts_stop();
            return false;
        }
    }
    return true;
}

static void stop_mirror(void)
{
    framebuffer_console_vts_stop();
    mirrored = false;
    if (release_shadow(&terminal)) { shadow_pages = 0; }
}

static bool same(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

static void information(void)
{
    switch (status) {
        case FB_ABSENT: console_write("Framebuffer: no enabled firmware simple-framebuffer.\n"); return;
        case FB_HANDOFF: console_write("Framebuffer: unsupported device-tree handoff.\n"); return;
        case FB_GEOMETRY: console_write("Framebuffer: unsupported format or unsafe geometry.\n"); return;
        case FB_MEMORY: console_write("Framebuffer: unsafe or conflicting memory range.\n"); return;
        case FB_READY: break;
    }
    console_write(
        external    ? "Framebuffer: VirtIO GPU "
            : ramfb ? "Framebuffer: QEMU ramfb "
                    : "Framebuffer: firmware ");
    console_u64(mode.width);
    console_putc('x');
    console_u64(mode.height);
    console_putc(' ');
    console_write(fb_format_name(mode.format));
    console_write(" stride=");
    console_u64(mode.stride);
    console_write(" base=");
    console_hex(mode.base);
    console_write(" bytes=");
    console_u64(mode.size);
    console_write(mirrored ? " mirror=on\n" : " mirror=off\n");
    if (mirrored) {
        console_write("HDMI text columns=");
        console_u64(terminal.columns);
        console_write(" rows=");
        console_u64(terminal.rows);
        console_write(" shadow_pages=");
        console_u64(shadow_pages);
        console_write("\n");
    }
}

bool framebuffer_command(const char *line)
{
    if (same(line, "fbinfo")) {
        information();
        return true;
    }
    if (same(line, "fbfont 1") || same(line, "fbfont 2")) {
        if (!mirrored ||
            !fb_terminal_font(
                &terminal, (unsigned)(line[7] - '0'), (size_t)shadow_pages * PAGE_SIZE / sizeof(fb_cell))) {
            console_write("Framebuffer font unavailable.\n");
        } else {
            information();
        }
        return true;
    }
    if (same(line, "fbutf")) {
        console_write(
            "\033[2J\033[H\xe2\x94\x8c\xe2\x94\x80\xe2\x94\x90\n"
            "\xe2\x94\x82"
            "A\xe2\x94\x82\n"
            "\xe2\x94\x94\xe2\x94\x80\xe2\x94\x98\n");
        return true;
    }
    if (same(line, "fbansi")) {
        if (!mirrored) {
            console_write("Enable the HDMI console with fbon first.\n");
            return true;
        }
        console_write("\033[2J\033[H\033[91mRED\033[0m\033[2;1H\033[92mGREEN\033[0m\033[K\n");
        return true;
    }
    if (same(line, "fboff")) {
        stop_mirror();
        console_write("HDMI console mirror off.\n");
        return true;
    }
    bool pattern = same(line, "fbtest");
    if (!pattern && !same(line, "fbon")) { return false; }
    if (status != FB_READY) {
        information();
        return true;
    }
    if (!mmu_enabled() || !mmu_dma_buffer(mode.base, (size_t)mode.size)) {
        console_write("Framebuffer requires the verified MMU mapping. Use mmuinit.\n");
        return true;
    }
    if (pattern) {
        stop_mirror();
        struct fb_terminal bars = {.mode = mode, .pixels = (void *)(uintptr_t)mode.base};
        fb_terminal_pattern(&bars);
        __asm__ volatile("dsb oshst" ::: "memory");
        framebuffer_present();
        console_write("Framebuffer test drawn. Look for red, green, blue and white bars.\n");
    } else if (framebuffer_console_start()) {
        console_write("OurOS HDMI console mirror on.\n");
    }
    return true;
}
