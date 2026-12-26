#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "limine.h"
#include "font.h"

/* ---------------- Limine requests ---------------- */
__attribute__((used, section(".requests")))
LIMINE_BASE_REVISION(2);

__attribute__((used, section(".requests")))
static volatile struct limine_framebuffer_request framebuffer_request = {
    .id = LIMINE_FRAMEBUFFER_REQUEST,
    .revision = 0
};

static volatile uint8_t kernel_stack[65536] __attribute__((aligned(16)));

__attribute__((used, section(".requests")))
static volatile struct limine_stack_size_request stack_size_request = {
    .id = LIMINE_STACK_SIZE_REQUEST,
    .revision = 0,
    .stack_size = 65536
};

__attribute__((used, section(".requests_start_marker")))
LIMINE_REQUESTS_START_MARKER;

__attribute__((used, section(".requests_end_marker")))
LIMINE_REQUESTS_END_MARKER;

/* ---------------- Basic libc replacements ---------------- */
void *memcpy(void *dest, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dest;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < n; i++) d[i] = s[i];
    return dest;
}
void *memset(void *s, int c, size_t n) {
    uint8_t *p = (uint8_t *)s;
    for (size_t i = 0; i < n; i++) p[i] = (uint8_t)c;
    return s;
}
void *memmove(void *dest, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dest;
    const uint8_t *s = (const uint8_t *)src;
    if (d < s) {
        for (size_t i = 0; i < n; i++) d[i] = s[i];
    } else if (d > s) {
        for (size_t i = n; i > 0; i--) d[i - 1] = s[i - 1];
    }
    return dest;
}
int memcmp(const void *s1, const void *s2, size_t n) {
    const uint8_t *a = (const uint8_t *)s1;
    const uint8_t *b = (const uint8_t *)s2;
    for (size_t i = 0; i < n; i++) {
        if (a[i] != b[i]) return (int)a[i] - (int)b[i];
    }
    return 0;
}
size_t strlen(const char *s) {
    size_t n = 0;
    while (s[n]) n++;
    return n;
}

/* ---------------- Port I/O ---------------- */
static inline void outb(uint16_t port, uint8_t val) {
    __asm__ volatile ("outb %0, %1" : : "a"(val), "Nd"(port));
}
static inline uint8_t inb(uint16_t port) {
    uint8_t ret;
    __asm__ volatile ("inb %1, %0" : "=a"(ret) : "Nd"(port));
    return ret;
}
static inline void io_wait(void) {
    outb(0x80, 0);
}

/* ---------------- Framebuffer ---------------- */
static struct limine_framebuffer *fb = NULL;
static uint32_t *fb_ptr = NULL;
static uint64_t fb_width = 0;
static uint64_t fb_height = 0;
static uint64_t fb_pitch_pixels = 0;

static inline void put_pixel(int x, int y, uint32_t color) {
    if (x < 0 || y < 0 || (uint64_t)x >= fb_width || (uint64_t)y >= fb_height) return;
    fb_ptr[(uint64_t)y * fb_pitch_pixels + (uint64_t)x] = color;
}

static uint32_t blend(uint32_t bg, uint32_t fg, uint8_t alpha) {
    uint32_t br = (bg >> 16) & 0xFF, bgc = (bg >> 8) & 0xFF, bb = bg & 0xFF;
    uint32_t fr = (fg >> 16) & 0xFF, fgc = (fg >> 8) & 0xFF, fbv = fg & 0xFF;
    uint32_t r = (fr * alpha + br * (255 - alpha)) / 255;
    uint32_t g = (fgc * alpha + bgc * (255 - alpha)) / 255;
    uint32_t b = (fbv * alpha + bb * (255 - alpha)) / 255;
    return 0xFF000000u | (r << 16) | (g << 8) | b;
}

static void fill_rect(int x, int y, int w, int h, uint32_t color) {
    int x0 = x < 0 ? 0 : x;
    int y0 = y < 0 ? 0 : y;
    int x1 = (x + w > (int)fb_width) ? (int)fb_width : x + w;
    int y1 = (y + h > (int)fb_height) ? (int)fb_height : y + h;
    for (int yy = y0; yy < y1; yy++) {
        for (int xx = x0; xx < x1; xx++) {
            fb_ptr[(uint64_t)yy * fb_pitch_pixels + (uint64_t)xx] = color;
        }
    }
}

static void fill_rect_alpha(int x, int y, int w, int h, uint32_t color, uint8_t alpha) {
    int x0 = x < 0 ? 0 : x;
    int y0 = y < 0 ? 0 : y;
    int x1 = (x + w > (int)fb_width) ? (int)fb_width : x + w;
    int y1 = (y + h > (int)fb_height) ? (int)fb_height : y + h;
    for (int yy = y0; yy < y1; yy++) {
        for (int xx = x0; xx < x1; xx++) {
            uint32_t *p = &fb_ptr[(uint64_t)yy * fb_pitch_pixels + (uint64_t)xx];
            *p = blend(*p, color, alpha);
        }
    }
}

static void draw_rect(int x, int y, int w, int h, uint32_t color) {
    for (int i = 0; i < w; i++) { put_pixel(x + i, y, color); put_pixel(x + i, y + h - 1, color); }
    for (int i = 0; i < h; i++) { put_pixel(x, y + i, color); put_pixel(x + w - 1, y + i, color); }
}

static void draw_char(int x, int y, char c, uint32_t color, int scale) {
    unsigned char uc = (unsigned char)c;
    if (uc < 32 || uc > 127) uc = '?';
    const uint8_t *glyph = FONT_8X16[uc - 32];
    for (int row = 0; row < 16; row++) {
        uint8_t bits = glyph[row];
        for (int col = 0; col < 8; col++) {
            if (bits & (1 << (7 - col))) {
                for (int sy = 0; sy < scale; sy++) {
                    for (int sx = 0; sx < scale; sx++) {
                        put_pixel(x + col * scale + sx, y + row * scale + sy, color);
                    }
                }
            }
        }
    }
}

static void draw_string(int x, int y, const char *s, uint32_t color, int scale) {
    int cx = x;
    int cy = y;
    while (*s) {
        if (*s == '\n') {
            cx = x;
            cy += 16 * scale;
        } else {
            draw_char(cx, cy, *s, color, scale);
            cx += 8 * scale;
        }
        s++;
    }
}

static void draw_char_bg(int x, int y, char c, uint32_t fg, uint32_t bg, int scale) {
    fill_rect(x, y, 8 * scale, 16 * scale, bg);
    draw_char(x, y, c, fg, scale);
}

/* ---------------- Simple UI ---------------- */
static void draw_gradient_bg(void) {
    /* Vertical gradient: deep navy -> teal */
    for (uint64_t y = 0; y < fb_height; y++) {
        uint32_t t = (uint32_t)((y * 255) / (fb_height ? fb_height : 1));
        uint8_t r = (uint8_t)(10 + (20 * t) / 255);
        uint8_t g = (uint8_t)(30 + (90 * t) / 255);
        uint8_t b = (uint8_t)(70 + (120 * t) / 255);
        uint32_t color = 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
        for (uint64_t x = 0; x < fb_width; x++) {
            fb_ptr[y * fb_pitch_pixels + x] = color;
        }
    }
    /* soft decorative circles (simple) */
    /* draw a few light blobs */
    for (int cy = 0; cy < (int)fb_height; cy++) {
        for (int cx = 0; cx < (int)fb_width; cx++) {
            int dx = cx - (int)fb_width * 4 / 5;
            int dy = cy - (int)fb_height / 5;
            int d2 = dx*dx + dy*dy;
            if (d2 < 180*180) {
                uint32_t *p = &fb_ptr[(uint64_t)cy * fb_pitch_pixels + (uint64_t)cx];
                *p = blend(*p, 0x00A8FF, (uint8_t)(40 - (d2 * 40) / (180*180)));
            }
            int dx2 = cx - (int)fb_width / 6;
            int dy2 = cy - (int)fb_height * 4 / 5;
            int d22 = dx2*dx2 + dy2*dy2;
            if (d22 < 220*220) {
                uint32_t *p = &fb_ptr[(uint64_t)cy * fb_pitch_pixels + (uint64_t)cx];
                *p = blend(*p, 0x7C4DFF, (uint8_t)(35 - (d22 * 35) / (220*220)));
            }
        }
    }
}

static void draw_shadow(int x, int y, int w, int h, int radius) {
    for (int i = radius; i > 0; i--) {
        uint8_t a = (uint8_t)(30 * (radius - i + 1) / radius);
        fill_rect_alpha(x - i + 4, y - i + 6, w + i * 2, h + i * 2, 0x000000, a);
    }
}

static void draw_window(int x, int y, int w, int h, const char *title) {
    draw_shadow(x, y, w, h, 12);
    /* window body */
    fill_rect(x, y, w, h, 0xFFF4F7FB);
    /* title bar */
    fill_rect(x, y, w, 36, 0xFF1E2A44);
    /* title bar accent line */
    fill_rect(x, y + 36, w, 2, 0xFF3D7BFF);
    /* border */
    draw_rect(x, y, w, h, 0xFF2A3A5A);
    /* title text */
    draw_string(x + 12, y + 10, title, 0xFFFFFFFF, 1);
    /* window buttons (right side) */
    int bx = x + w - 20;
    int by = y + 12;
    /* close */
    fill_rect(bx - 2, by - 2, 14, 14, 0xFFE05A5A);
    draw_string(bx + 1, by - 1, "X", 0xFFFFFFFF, 1);
    /* maximize */
    fill_rect(bx - 24, by - 2, 14, 14, 0xFF4A5A78);
    draw_rect(bx - 21, by + 1, 8, 8, 0xFFFFFFFF);
    /* minimize */
    fill_rect(bx - 46, by - 2, 14, 14, 0xFF4A5A78);
    fill_rect(bx - 43, by + 7, 8, 2, 0xFFFFFFFF);
}

static void draw_taskbar(void) {
    int th = 44;
    int y = (int)fb_height - th;
    fill_rect_alpha(0, y, (int)fb_width, th, 0x101A2E, 220);
    fill_rect(0, y, (int)fb_width, 1, 0xFF3A4A6A);
    /* start button */
    fill_rect(8, y + 7, 90, 30, 0xFF2F6FED);
    draw_rect(8, y + 7, 90, 30, 0xFF5A9BFF);
    draw_string(16, y + 14, "Meluis", 0xFFFFFFFF, 1);
    /* taskbar item */
    fill_rect(110, y + 7, 150, 30, 0xFF22314F);
    draw_rect(110, y + 7, 150, 30, 0xFF4A6A9A);
    draw_string(120, y + 14, "Welcome", 0xFFE8F0FF, 1);
    /* clock area */
    const char *clock = "12:00";
    int cw = (int)strlen(clock) * 8;
    draw_string((int)fb_width - cw - 16, y + 14, clock, 0xFFE8F0FF, 1);
}

static void draw_topbar(void) {
    fill_rect_alpha(0, 0, (int)fb_width, 28, 0x0D1628, 180);
    fill_rect(0, 28, (int)fb_width, 1, 0xFF334466);
    draw_string(12, 6, "Meluis OS 17  |  64-bit  |  QEMU/VirtualBox", 0xFFDCE8FF, 1);
    const char *right = "Framebuffer UI";
    int rw = (int)strlen(right) * 8;
    draw_string((int)fb_width - rw - 12, 6, right, 0xFF9CC8FF, 1);
}

static void draw_desktop_icon(int x, int y, const char *label) {
    /* simple folder/icon */
    fill_rect(x + 10, y, 28, 20, 0xFF4FA3FF);
    fill_rect(x + 8, y + 4, 36, 28, 0xFF6FC0FF);
    draw_rect(x + 8, y + 4, 36, 28, 0xFFB8E4FF);
    int lw = (int)strlen(label) * 8;
    draw_string(x + 26 - lw / 2, y + 38, label, 0xFFFFFFFF, 1);
}

/* ---------------- Mouse cursor ---------------- */
static int mouse_x = 100;
static int mouse_y = 100;
static uint32_t backbuf[16 * 16];
static bool backbuf_saved = false;
static int backbuf_x = 0, backbuf_y = 0;

static const char *cursor_shape[16] = {
    "X...............",
    "XX..............",
    "X#X.............",
    "X##X............",
    "X###X...........",
    "X####X..........",
    "X#####X.........",
    "X######X........",
    "X#######X.......",
    "X########X......",
    "X#####XXXXX.....",
    "X##X##X.........",
    "X#X.X##X........",
    "XX..X##X........",
    "X....X##X.......",
    "......XX........"
};

static void save_cursor_bg(int x, int y) {
    backbuf_x = x; backbuf_y = y;
    for (int j = 0; j < 16; j++) {
        for (int i = 0; i < 16; i++) {
            int px = x + i, py = y + j;
            if (px >= 0 && py >= 0 && (uint64_t)px < fb_width && (uint64_t)py < fb_height)
                backbuf[j * 16 + i] = fb_ptr[(uint64_t)py * fb_pitch_pixels + (uint64_t)px];
            else
                backbuf[j * 16 + i] = 0;
        }
    }
    backbuf_saved = true;
}

static void restore_cursor_bg(void) {
    if (!backbuf_saved) return;
    for (int j = 0; j < 16; j++) {
        for (int i = 0; i < 16; i++) {
            int px = backbuf_x + i, py = backbuf_y + j;
            if (px >= 0 && py >= 0 && (uint64_t)px < fb_width && (uint64_t)py < fb_height)
                fb_ptr[(uint64_t)py * fb_pitch_pixels + (uint64_t)px] = backbuf[j * 16 + i];
        }
    }
}

static void draw_cursor(int x, int y) {
    for (int j = 0; j < 16; j++) {
        for (int i = 0; i < 16; i++) {
            char c = cursor_shape[j][i];
            if (c == 'X') put_pixel(x + i, y + j, 0xFF000000);
            else if (c == '#') put_pixel(x + i, y + j, 0xFFFFFFFF);
        }
    }
}

/* ---------------- IDT / Interrupts ---------------- */
struct idt_entry {
    uint16_t offset_low;
    uint16_t selector;
    uint8_t  ist;
    uint8_t  type_attr;
    uint16_t offset_mid;
    uint32_t offset_high;
    uint32_t zero;
} __attribute__((packed));

struct idt_ptr {
    uint16_t limit;
    uint64_t base;
} __attribute__((packed));

static struct idt_entry idt[256];
static struct idt_ptr idtp;

extern void isr_irq0(void);
extern void isr_irq1(void);
extern void isr_irq12(void);
extern void isr_default(void);

static uint16_t get_cs(void) {
    uint16_t cs;
    __asm__ volatile ("mov %%cs, %0" : "=r"(cs));
    return cs;
}

static void idt_set_gate(uint8_t num, uint64_t handler, uint8_t flags) {
    idt[num].offset_low = (uint16_t)(handler & 0xFFFF);
    idt[num].selector = get_cs();
    idt[num].ist = 0;
    idt[num].type_attr = flags;
    idt[num].offset_mid = (uint16_t)((handler >> 16) & 0xFFFF);
    idt[num].offset_high = (uint32_t)((handler >> 32) & 0xFFFFFFFF);
    idt[num].zero = 0;
}

/* PIC */
static void pic_remap(void) {
    outb(0x20, 0x11); io_wait();
    outb(0xA0, 0x11); io_wait();
    outb(0x21, 0x20); io_wait();
    outb(0xA1, 0x28); io_wait();
    outb(0x21, 0x04); io_wait();
    outb(0xA1, 0x02); io_wait();
    outb(0x21, 0x01); io_wait();
    outb(0xA1, 0x01); io_wait();
    /* unmask IRQ1 (keyboard) and IRQ2 (cascade) and IRQ12 (mouse) */
    outb(0x21, 0xF8); /* 11111000 - enable IRQ0,1,2 */
    outb(0xA1, 0xEF); /* 11101111 - enable IRQ12 */
}

static inline void pic_eoi(uint8_t irq) {
    if (irq >= 8) outb(0xA0, 0x20);
    outb(0x20, 0x20);
}

/* ---------------- Keyboard ---------------- */
static char keymap[128] = {
    0,  27,'1','2','3','4','5','6','7','8','9','0','-','=', '\b',
    '\t','q','w','e','r','t','y','u','i','o','p','[',']','\n', 0,
    'a','s','d','f','g','h','j','k','l',';','\'','`', 0,'\\',
    'z','x','c','v','b','n','m',',','.','/', 0,'*', 0,' ', 0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0
};
static char keymap_shift[128] = {
    0,  27,'!','@','#','$','%','^','&','*','(',')','_','+', '\b',
    '\t','Q','W','E','R','T','Y','U','I','O','P','{','}','\n', 0,
    'A','S','D','F','G','H','J','K','L',':','"','~', 0,'|',
    'Z','X','C','V','B','N','M','<','>','?', 0,'*', 0,' ', 0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0
};

static bool shift_down = false;
static volatile bool key_pending = false;
static volatile char last_char = 0;

/* ---------------- Mouse (PS/2) ---------------- */
static uint8_t mouse_cycle = 0;
static int8_t mouse_packet[3];
static volatile bool mouse_moved = false;

static void mouse_wait(uint8_t type) {
    uint32_t timeout = 100000;
    if (type == 0) {
        while (timeout--) { if ((inb(0x64) & 1) == 1) return; }
    } else {
        while (timeout--) { if ((inb(0x64) & 2) == 0) return; }
    }
}

static void mouse_write(uint8_t write) {
    mouse_wait(1);
    outb(0x64, 0xD4);
    mouse_wait(1);
    outb(0x60, write);
}

static uint8_t mouse_read(void) {
    mouse_wait(0);
    return inb(0x60);
}

static void mouse_init(void) {
    mouse_wait(1);
    outb(0x64, 0xA8); /* enable auxiliary device */
    mouse_wait(1);
    outb(0x64, 0x20); /* get compaq status */
    mouse_wait(0);
    uint8_t status = inb(0x60);
    status |= 2;  /* enable IRQ12 */
    status &= ~0x20; /* enable mouse clock */
    mouse_wait(1);
    outb(0x64, 0x60);
    mouse_wait(1);
    outb(0x60, status);

    mouse_write(0xF6);
    mouse_read();
    mouse_write(0xF4); /* enable streaming */
    mouse_read();
}

/* ---------------- Interrupt handlers (C side) ---------------- */
static int term_x = 0;
static int term_y = 0;
static int term_x0 = 0;
static int term_y0 = 0;
static int term_w = 0;
static int term_h = 0;
static int term_cols = 0;
static int term_rows = 0;

static void term_scroll_if_needed(void);

static void term_putc(char c) {
    if (c == '\n') {
        term_x = term_x0;
        term_y += 16;
        term_scroll_if_needed();
        return;
    }
    if (c == '\b') {
        if (term_x > term_x0) {
            term_x -= 8;
            fill_rect(term_x, term_y, 8, 16, 0xFFFBFCFE);
        }
        return;
    }
    if (term_x + 8 > term_x0 + term_w) {
        term_x = term_x0;
        term_y += 16;
    }
    term_scroll_if_needed();
    draw_char_bg(term_x, term_y, c, 0xFF1A2436, 0xFFFBFCFE, 1);
    term_x += 8;
}

static void term_print(const char *s) {
    while (*s) term_putc(*s++);
}

static void term_scroll_if_needed(void) {
    int max_y = term_y0 + term_rows * 16;
    if (term_y + 16 <= max_y) return;
    /* scroll up by one line (16 px) */
    int lines_h = term_rows * 16;
    for (int row = 0; row < lines_h - 16; row++) {
        uint32_t *dst = &fb_ptr[(uint64_t)(term_y0 + row) * fb_pitch_pixels + (uint64_t)term_x0];
        uint32_t *src = &fb_ptr[(uint64_t)(term_y0 + row + 16) * fb_pitch_pixels + (uint64_t)term_x0];
        for (int col = 0; col < term_w; col++) dst[col] = src[col];
    }
    /* clear last line */
    fill_rect(term_x0, term_y0 + lines_h - 16, term_w, 16, 0xFFFBFCFE);
    term_y = term_y0 + lines_h - 16;
}

void irq0_handler_c(void) {
    pic_eoi(0);
}

void irq1_handler_c(void) {
    uint8_t sc = inb(0x60);
    if (sc & 0x80) {
        uint8_t released = sc & 0x7F;
        if (released == 42 || released == 54) shift_down = false;
    } else {
        if (sc == 42 || sc == 54) { shift_down = true; }
        else {
            char c = shift_down ? keymap_shift[sc] : keymap[sc];
            if (c) { last_char = c; key_pending = true; }
        }
    }
    pic_eoi(1);
}

void irq12_handler_c(void) {
    uint8_t status = inb(0x64);
    if (!(status & 0x20)) { pic_eoi(12); return; }
    uint8_t b = inb(0x60);
    if (mouse_cycle == 0) {
        if (!(b & 0x08)) { pic_eoi(12); return; } /* sync bit */
        mouse_packet[0] = (int8_t)b;
        mouse_cycle = 1;
    } else if (mouse_cycle == 1) {
        mouse_packet[1] = (int8_t)b;
        mouse_cycle = 2;
    } else {
        mouse_packet[2] = (int8_t)b;
        mouse_cycle = 0;

        if (!(mouse_packet[0] & 0xC0)) { /* no overflow */
            restore_cursor_bg();
            mouse_x += mouse_packet[1];
            mouse_y -= mouse_packet[2];
            if (mouse_x < 0) mouse_x = 0;
            if (mouse_y < 0) mouse_y = 0;
            if (mouse_x >= (int)fb_width) mouse_x = (int)fb_width - 1;
            if (mouse_y >= (int)fb_height) mouse_y = (int)fb_height - 1;
            save_cursor_bg(mouse_x, mouse_y);
            draw_cursor(mouse_x, mouse_y);
            mouse_moved = true;
        }
    }
    pic_eoi(12);
}

void default_handler_c(void) {
    /* spurious / unhandled */
}

/* ---------------- IDT setup ---------------- */
static void idt_init(void) {
    for (int i = 0; i < 256; i++) {
        idt_set_gate((uint8_t)i, (uint64_t)isr_default, 0x8E);
    }
    idt_set_gate(32, (uint64_t)isr_irq0, 0x8E);   /* PIT */
    idt_set_gate(33, (uint64_t)isr_irq1, 0x8E);   /* keyboard */
    idt_set_gate(44, (uint64_t)isr_irq12, 0x8E);  /* mouse */

    idtp.limit = (uint16_t)(sizeof(idt) - 1);
    idtp.base = (uint64_t)&idt;
    __asm__ volatile ("lidt %0" : : "m"(idtp));
}

/* ---------------- Helpers ---------------- */
static void draw_info_block(int x, int y) {
    draw_string(x, y,      "System Information", 0xFF1E2A44, 1);
    fill_rect(x, y + 20, 260, 2, 0xFF3D7BFF);
    draw_string(x, y + 32, "OS      : Meluis OS 17", 0xFF33445C, 1);
    draw_string(x, y + 52, "Arch    : x86_64 (64-bit)", 0xFF33445C, 1);
    draw_string(x, y + 72, "Boot    : Limine", 0xFF33445C, 1);
    draw_string(x, y + 92, "Mode    : Graphical Framebuffer", 0xFF33445C, 1);
    draw_string(x, y + 112,"Display : ", 0xFF33445C, 1);

    /* print resolution manually */
    char buf[32];
    /* width */
    uint64_t w = fb_width, h = fb_height;
    char tmp[16]; int ti = 0;
    if (w == 0) { tmp[ti++]='0'; }
    else { char r[16]; int ri=0; while(w>0){r[ri++]=(char)('0'+(w%10)); w/=10;} while(ri--) tmp[ti++]=r[ri]; }
    tmp[ti++]='x';
    if (h == 0) { tmp[ti++]='0'; }
    else { char r[16]; int ri=0; while(h>0){r[ri++]=(char)('0'+(h%10)); h/=10;} while(ri--) tmp[ti++]=r[ri]; }
    tmp[ti]=0;
    draw_string(x + 80, y + 112, tmp, 0xFF1E7A4A, 1);
}

static void draw_welcome_content(int wx, int wy, int ww, int wh) {
    /* left panel */
    fill_rect(wx + 1, wy + 38, ww - 2, wh - 39, 0xFFFBFCFE);
    fill_rect(wx + 20, wy + 60, ww - 40, 1, 0xFFD7E2F2);

    draw_string(wx + 20, wy + 56, "Welcome to Meluis OS 17", 0xFF1F4FA3, 2);
    draw_string(wx + 20, wy + 96, "A clean 64-bit graphical hobby OS.", 0xFF4A5A70, 1);

    draw_info_block(wx + 20, wy + 130);

    /* right tip box */
    int bx = wx + ww - 300;
    int by = wy + 130;
    if (bx > wx + 320) {
        fill_rect(bx, by, 260, 150, 0xFFF0F6FF);
        draw_rect(bx, by, 260, 150, 0xFFB9D3FF);
        draw_string(bx + 12, by + 12, "Quick Tips", 0xFF1F4FA3, 1);
        draw_string(bx + 12, by + 36, "- Type on your keyboard", 0xFF33445C, 1);
        draw_string(bx + 12, by + 56, "- Move the PS/2 mouse", 0xFF33445C, 1);
        draw_string(bx + 12, by + 76, "- Runs on QEMU/VirtualBox", 0xFF33445C, 1);
        draw_string(bx + 12, by + 96, "- 64-bit Limine boot", 0xFF33445C, 1);
        draw_string(bx + 12, by + 120,"- UI: framebuffer (no VGA)", 0xFF33445C, 1);
    }

    /* terminal/input area */
    int tx = wx + 20;
    int ty = wy + wh - 170;
    int tw = ww - 40;
    int th = 130;
    fill_rect(tx, ty, tw, th, 0xFFFFFFFF);
    draw_rect(tx, ty, tw, th, 0xFF9AB4D8);
    fill_rect(tx, ty, tw, 24, 0xFFEAF2FF);
    draw_string(tx + 8, ty + 4, "Terminal - type something:", 0xFF2A3A5A, 1);
    fill_rect(tx + 1, ty + 24, tw - 2, th - 25, 0xFFFBFCFE);

    term_x0 = tx + 8;
    term_y0 = ty + 32;
    term_w = tw - 16;
    term_h = th - 40;
    term_cols = term_w / 8;
    term_rows = term_h / 16;
    term_x = term_x0;
    term_y = term_y0;

    term_print("meluis@os17:~$ Welcome!\n");
    term_print("meluis@os17:~$ Keyboard ready. Try typing...\n");
    term_print("meluis@os17:~$ ");
}

/* ---------------- Kernel entry ---------------- */
void kernel_main(void) {
    if (LIMINE_BASE_REVISION_SUPPORTED == false) {
        for (;;) __asm__ volatile ("hlt");
    }

    if (framebuffer_request.response == NULL ||
        framebuffer_request.response->framebuffer_count < 1) {
        for (;;) __asm__ volatile ("hlt");
    }

    fb = framebuffer_request.response->framebuffers[0];
    fb_ptr = (uint32_t *)fb->address;
    fb_width = fb->width;
    fb_height = fb->height;
    fb_pitch_pixels = fb->pitch / 4;

    /* Draw UI */
    draw_gradient_bg();
    draw_topbar();

    /* desktop icons */
    draw_desktop_icon(30, 60, "My PC");
    draw_desktop_icon(30, 140, "Notes");
    draw_desktop_icon(30, 220, "About");

    /* main window */
    int ww = (int)fb_width * 2 / 3;
    int wh = (int)fb_height * 2 / 3;
    if (ww < 640) ww = (int)fb_width - 80;
    if (wh < 420) wh = (int)fb_height - 120;
    if (ww > (int)fb_width - 40) ww = (int)fb_width - 40;
    if (wh > (int)fb_height - 100) wh = (int)fb_height - 100;
    int wx = ((int)fb_width - ww) / 2;
    int wy = ((int)fb_height - wh) / 2 - 10;
    if (wy < 40) wy = 40;

    draw_window(wx, wy, ww, wh, "Meluis OS 17 - Welcome");
    draw_welcome_content(wx, wy, ww, wh);

    draw_taskbar();

    /* initial cursor */
    mouse_x = (int)fb_width / 2;
    mouse_y = (int)fb_height / 2;
    save_cursor_bg(mouse_x, mouse_y);
    draw_cursor(mouse_x, mouse_y);

    /* interrupts */
    pic_remap();
    idt_init();
    mouse_init();
    __asm__ volatile ("sti");

    /* Main loop: echo keyboard input into terminal area */
    for (;;) {
        __asm__ volatile ("hlt");
        if (key_pending) {
            char c = last_char;
            key_pending = false;
            /* draw character in terminal window */
            /* redraw cursor over it cleanly */
            restore_cursor_bg();
            if (c == '\n') {
                term_putc('\n');
                term_print("meluis@os17:~$ ");
            } else {
                term_putc(c);
            }
            save_cursor_bg(mouse_x, mouse_y);
            draw_cursor(mouse_x, mouse_y);
        }
    }
}