#include "runtime_internal.h"

/* Initialization runs on the boot CPU; subsequent writes are serialized
 * by the existing x86 console lock. */
static struct fb_terminal console_terminal;
static bool console_ready;

static void x86_framebuffer_putc(char byte)
{
    if (__atomic_load_n(&console_ready, __ATOMIC_ACQUIRE)) { fb_terminal_putc(&console_terminal, byte); }
}

bool x86_gop_init(const struct x86_efi_handoff *boot)
{
    if (boot->format > 1 || boot->stride > UINT32_MAX / 4 || boot->framebuffer < 0x10000000 ||
        boot->framebuffer >= UINT64_C(0x100000000) ||
        boot->framebuffer_bytes > UINT64_C(0x100000000) - boot->framebuffer) {
        return false;
    }
    struct fb_mode mode = {boot->framebuffer, boot->framebuffer_bytes, boot->width,
                           boot->height,      boot->stride * 4,        boot->format ? FB_XRGB8888 : FB_XBGR8888};
    if (!fb_mode_valid(&mode)) { return false; }
    const uint64_t span = UINT64_C(0x200000);
    uint64_t begin = mode.base & ~(span - 1), limit = (mode.base + mode.size + span - 1) & ~(span - 1);
    for (uint64_t at = 0; at < boot->map_bytes; at += boot->descriptor_bytes) {
        struct efi_descriptor row;
        memcpy(&row, (const void *)(uintptr_t)(boot->map + at), sizeof(row));
        if (row.physical < limit && begin < row.physical + row.pages * X86_PAGE && row.type != 0 && row.type != 11 &&
            row.type != 12) {
            return false;
        }
    }
    extern uint64_t x86_pd[];
    for (uint64_t page = begin; page < limit; page += span) { x86_pd[page / span] |= 1u << 4; }
    uint64_t root;
    __asm__ volatile("mov %%cr3,%0; mov %0,%%cr3" : "=&r"(root)::"memory");
    size_t count = fb_terminal_cells(&mode);
    if (!count || count > 512 * 270) { return false; }
    fb_cell *cells = x86_kheap_alloc(count * sizeof(*cells));
    if (!cells) { return false; }
    if (!fb_terminal_attach(&console_terminal, &mode, (void *)(uintptr_t)mode.base, cells, count)) {
        (void)x86_kheap_free(cells);
        return false;
    }
    fb_terminal_pattern(&console_terminal);
    volatile const uint32_t *pixels = (void *)(uintptr_t)mode.base;
    bool ok = pixels[0] == fb_pixel_color(mode.format, 0xff0000) &&
        pixels[mode.width - 1] == fb_pixel_color(mode.format, 0xffffff);
    fb_terminal_clear(&console_terminal);
    const char *message = "OurOS UEFI framebuffer\nSerial console available.";
    for (; *message; ++message) { fb_terminal_putc(&console_terminal, *message); }
    fb_terminal_repaint(&console_terminal);
    ok = ok && fb_terminal_codepoint(&console_terminal, 0, 0) == 'O';
    /* Prove that the retained terminal scrolls before enabling live output. */
    fb_terminal_clear(&console_terminal);
    for (unsigned row = 0; row < console_terminal.rows; ++row) {
        fb_terminal_putc(&console_terminal, row == 0 ? 'A' : row == 1 ? 'B' : 'C');
        fb_terminal_putc(&console_terminal, '\n');
    }
    if (console_terminal.rows > 1) { ok = ok && fb_terminal_codepoint(&console_terminal, 0, 0) == 'B'; }
    fb_terminal_clear(&console_terminal);
    if (!ok) {
        (void)x86_kheap_free(cells);
        return false;
    }
    __atomic_store_n(&console_ready, true, __ATOMIC_RELEASE);
    return true;
}

static struct x86_spinlock console_lock;
static bool skip_lf;
static uint64_t console_idle_waits;
static bool keyboard_present = true;

void x86_console_keyboard(bool present) { keyboard_present = present; }
bool x86_console_keyboard_present(void) { return keyboard_present; }
uint64_t x86_console_idle_count(void) { return __atomic_load_n(&console_idle_waits, __ATOMIC_RELAXED); }

static uint8_t in8(uint16_t port)
{
    uint8_t value;
    __asm__ volatile("inb %1,%0" : "=a"(value) : "Nd"(port));
    return value;
}

void x86_uart_init(void)
{
    x86_out8(COM + 1, 0);
    x86_out8(COM + 3, 0x80);
    x86_out8(COM, 1);
    x86_out8(COM + 1, 0);
    x86_out8(COM + 3, 3);
    x86_out8(COM + 2, 0xc7);
    x86_out8(COM + 4, 0x0b);
}

static void put_raw(char ch)
{
    while (!(in8(0x3f8 + 5) & 0x20)) {}
    x86_out8(0x3f8, (uint8_t)ch);
}

void x86_console_print(const char *s)
{
    struct x86_lock_guard g = x86_lock(&console_lock);
    while (*s) {
        put_raw(*s);
        x86_framebuffer_putc(*s++);
    }
    x86_unlock(g);
}

static int keyboard_char(void)
{
    static struct ps2_keyboard keyboard;
    static struct x86_spinlock keyboard_lock;
    struct x86_lock_guard guard = x86_lock(&keyboard_lock);
    int input = x86_usb_keyboard_getc();
    for (unsigned i = 0; keyboard_present && input < 0 && i < 16; ++i) {
        uint8_t status = in8(0x64);
        if (!(status & 1) || status == 0xff) { break; }
        input = ps2_keyboard_byte(&keyboard, status, in8(0x60));
        if (input >= 0) { break; }
    }
    x86_unlock(guard);
    return input;
}

#ifdef OUROS_X86_SHARED_CORE
void uart_putc(char c) { put_raw(c); }
int uart_getc(void) { return in8(COM + 5) & 1 ? in8(COM) : keyboard_char(); }
void framebuffer_console_putc(char c) { x86_framebuffer_putc(c); }
bool framebuffer_device_mode(struct fb_mode *mode)
{
    if (!__atomic_load_n(&console_ready, __ATOMIC_ACQUIRE)) { return false; }
    *mode = console_terminal.mode;
    return true;
}
void framebuffer_service(void) {}
bool framebuffer_console_size(unsigned *columns, unsigned *rows)
{
    if (!__atomic_load_n(&console_ready, __ATOMIC_ACQUIRE)) { return false; }
    *columns = console_terminal.columns;
    *rows = console_terminal.rows;
    return true;
}
void framebuffer_console_vt_putc(unsigned vt, char c)
{
    if (!vt) { x86_framebuffer_putc(c); }
}
void framebuffer_console_vt_clear(unsigned vt)
{
    if (!vt && __atomic_load_n(&console_ready, __ATOMIC_ACQUIRE)) { fb_terminal_clear(&console_terminal); }
}
void framebuffer_console_clear_outputs(void) { framebuffer_console_vt_clear(0); }
void framebuffer_console_vts_select(unsigned vt) { (void)vt; }
#endif

int64_t x86_readline(struct process *p, uint64_t pointer, uint64_t capacity)
{
    if (!capacity || capacity > PAGE) { return UOS_EFAULT; }
    char *line = x86_kheap_alloc((size_t)capacity);
    if (!line) { return UOS_ENOMEM; }
    unsigned used = 0;
    bool overflow = false;
    for (;;) {
        int input;
        while ((input = (in8(COM + 5) & 1) ? in8(COM) : keyboard_char()) < 0) {
            if (p->cancel_pending) {
                (void)x86_kheap_free(line);
                return UOS_EINTR;
            }
            x86_poll_power_button();
            x86_poll_net();
            __atomic_add_fetch(&console_idle_waits, 1, __ATOMIC_RELAXED);
            /* Periodic LAPIC ticks bound the wait for polled input and network. */
            __asm__ volatile("sti; hlt; cli" ::: "memory");
        }
        unsigned c = (unsigned)input;
        if (c == '\n' && skip_lf) {
            skip_lf = false;
            continue;
        }
        skip_lf = c == '\r';
        if (c == '\r' || c == '\n') {
            x86_console_print("\r\n");
            break;
        }
        if (c == 4 && !used) {
            (void)x86_kheap_free(line);
            return UOS_EOF;
        }
        if (c == 8 || c == 127) {
            if (used && !overflow) {
                --used;
                x86_console_print("\b \b");
            }
        } else if (c >= 32 && c < 127) {
            if (used + 1 >= capacity) { overflow = true; }
            if (!overflow) {
                line[used++] = (char)c;
                char s[2] = {(char)c, 0};
                x86_console_print(s);
            }
        }
    }
    line[used] = 0;
    bool ok = x86_copy_to_user(p->mm, pointer, line, used + 1);
    (void)x86_kheap_free(line);
    if (!ok) { return UOS_EFAULT; }
    return overflow ? UOS_ERROR : (int64_t)used;
}
