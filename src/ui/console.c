/* Console de texto: grade de caracteres, rolagem, cursor e espelho na serial. */
#include "console.h"
#include "desktop_theme.h"
#include "gui.h"
#include "io.h"
#include "scheduler.h"

console_t consoles[LINUX_CONSOLES];
console_t *console = &consoles[0];
int serial_console_ready;
uint8_t linux_console_batch;
uint8_t console_shared;

void console_init(void)
{
    for (unsigned int i = 0; i < LINUX_CONSOLES; ++i) {
        console_t *c = &consoles[i];
        c->cells = i ? c->shadow : (volatile uint16_t *)0xB8000;
        c->cols = 80; c->rows = 25; c->scroll_bottom = 24;
        c->color = VGA_COLOR; c->sgr_fg = 15;
        c->cursor_visible = c->primary.cursor_visible = 1;
    }
}

void console_enter(void) { if (console_shared) scheduler_critical_enter(); }
void console_leave(void) { if (console_shared) scheduler_critical_leave(); }

console_t *console_select(console_t *target)
{
    console_t *previous = console;
    console = target;
    return previous;
}

void clear_screen(void)
{
    for (size_t i = 0; i < VGA_WIDTH * VGA_HEIGHT; ++i)
        VGA_MEMORY[i] = (uint16_t)((console->color << 8) | ' ');
    console->x = 0;
    console->y = 0;
    console->dirty = 1;
}

static void scroll_screen(void)
{
    for (size_t y = console->scroll_top; y < console->scroll_bottom; ++y)
        for (size_t x = 0; x < VGA_WIDTH; ++x)
            VGA_MEMORY[y * VGA_WIDTH + x] = VGA_MEMORY[(y + 1) * VGA_WIDTH + x];
    for (size_t x = 0; x < VGA_WIDTH; ++x)
        VGA_MEMORY[console->scroll_bottom * VGA_WIDTH + x] = (uint16_t)((console->color << 8) | ' ');
    console->y = console->scroll_bottom;
}

void scroll_region_down(size_t top, size_t bottom, size_t count)
{
    if (top > bottom || bottom >= VGA_HEIGHT) return;
    if (count > bottom - top + 1) count = bottom - top + 1;
    for (size_t y = bottom + 1; y-- > top + count;)
        for (size_t x = 0; x < VGA_WIDTH; ++x)
            VGA_MEMORY[y * VGA_WIDTH + x] = VGA_MEMORY[(y - count) * VGA_WIDTH + x];
    for (size_t y = top; y < top + count; ++y)
        for (size_t x = 0; x < VGA_WIDTH; ++x)
            VGA_MEMORY[y * VGA_WIDTH + x] = (uint16_t)((console->color << 8) | ' ');
}

void scroll_region_up(size_t top, size_t bottom, size_t count)
{
    if (top > bottom || bottom >= VGA_HEIGHT) return;
    if (count > bottom - top + 1) count = bottom - top + 1;
    for (size_t y = top; y + count <= bottom; ++y)
        for (size_t x = 0; x < VGA_WIDTH; ++x)
            VGA_MEMORY[y * VGA_WIDTH + x] = VGA_MEMORY[(y + count) * VGA_WIDTH + x];
    for (size_t y = bottom + 1 - count; y <= bottom; ++y)
        for (size_t x = 0; x < VGA_WIDTH; ++x)
            VGA_MEMORY[y * VGA_WIDTH + x] = (uint16_t)((console->color << 8) | ' ');
}

/* Writes diagnostics to the serial log only, never to the screen. */
void maios_debug_write(const char *text, size_t length)
{
    if (!serial_console_ready) return;
    for (size_t i = 0; i < length; ++i) {
        unsigned int spins = 1000000;
        while (!(inb(0x3FD) & 0x20) && --spins) { }
        if (spins) outb(0x3F8, (uint8_t)text[i]);
    }
}

/* The serial port is the stdio of the terminal that started QEMU. While the
 * desktop is up the console is shown in its own window, and mirroring it
 * there would let the host terminal react to the output: a BEL from Vim, for
 * example, makes it ask for attention and the window manager focuses it. */
int console_mirror_to_serial(void)
{
    return serial_console_ready && !gui_desktop_active;
}

static void put_cell(char c)
{
    if (console == &consoles[0] && console_mirror_to_serial() && !linux_console_batch) {
        unsigned int spins = 1000000;
        while (!(inb(0x3FD) & 0x20) && --spins) { }
        if (spins) outb(0x3F8, (uint8_t)c);
    }
    if (c == '\n' || c == '\r' || c == '\b') console->wrap_pending = 0;
    if (c == '\n') {
        console->x = 0;
        ++console->y;
    } else if (c == '\r') {
        console->x = 0;
    } else if (c == '\b') {
        if (console->x > 0) {
            --console->x;
            VGA_MEMORY[console->y * VGA_WIDTH + console->x] = (uint16_t)((console->color << 8) | ' ');
        }
    } else {
        if (console->wrap_pending) {
            console->wrap_pending = 0;
            console->x = 0;
            ++console->y;
            if (console->y == console->scroll_bottom + 1 || console->y >= VGA_HEIGHT)
                scroll_screen();
        }
        VGA_MEMORY[console->y * VGA_WIDTH + console->x] = (uint16_t)((console->color << 8) | (uint8_t)c);
        if (linux_console_batch && console->x + 1 == VGA_WIDTH) console->wrap_pending = 1;
        else if (++console->x == VGA_WIDTH) {
            console->x = 0;
            ++console->y;
        }
    }
    if (console->y == console->scroll_bottom + 1 || console->y >= VGA_HEIGHT)
        scroll_screen();
    update_hardware_cursor();
}

void put_char(char c)
{
    if (pacman_job_current()) { pacman_job_put(c); return; }
    console_enter();
    put_cell(c);
    console->dirty = 1;
    console_leave();
    if (!linux_console_batch) gui_terminal_flush();
}

void update_hardware_cursor(void)
{
    if (linux_console_batch || console != &consoles[0]) return;
    uint16_t position = (uint16_t)(console->y * VGA_WIDTH + console->x);
    outb(0x3D4, 0x0A);
    uint8_t start = inb(0x3D5);
    outb(0x3D4, 0x0A);
    outb(0x3D5, console->cursor_visible ? (uint8_t)(start & ~0x20u) :
                                           (uint8_t)(start | 0x20u));
    outb(0x3D4, 0x0F); outb(0x3D5, (uint8_t)position);
    outb(0x3D4, 0x0E); outb(0x3D5, (uint8_t)(position >> 8));
}

int term_defer_flush;

void maios_python_move_cursor_back(unsigned int count)
{
    while(count--){
        if(console->x)console->x--;
        else if(console->y){console->y--;console->x=VGA_WIDTH-1;}
    }
}

void maios_python_erase_line_from_cursor(unsigned int count)
{
    size_t x=console->x,y=console->y;
    while(count--&&y<VGA_HEIGHT){
        VGA_MEMORY[y*VGA_WIDTH+x]=(uint16_t)((console->color<<8)|' ');
        if(++x==VGA_WIDTH){x=0;y++;}
    }
}

void print(const char *text)
{
    if (pacman_job_current()) {
        while (*text) pacman_job_put(*text++);
        return;
    }
    ++term_defer_flush;
    while (*text)
        put_char(*text++);
    --term_defer_flush;
    gui_terminal_flush();
}
