/* Console de texto: grade de caracteres, rolagem, cursor e espelho na serial. */
#include "console.h"
#include "desktop_theme.h"
#include "gui.h"
#include "io.h"

uint16_t term_shadow[TERM_MAX_COLS * TERM_MAX_ROWS];
volatile uint16_t *term_cells = (volatile uint16_t *)0xB8000;
size_t term_cols = 80, term_rows = 25;
size_t cursor_x;
size_t cursor_y;
uint8_t color = VGA_COLOR;
int serial_console_ready;
uint8_t linux_console_batch;

/* VT100 "pending wrap": a Linux program that writes the last column leaves the
 * cursor there; the line only breaks when the next printable character comes.
 * ncurses (terminfo xenl) counts on it and positions relative to that column. */
uint8_t linux_wrap_pending;
size_t ansi_scroll_top, ansi_scroll_bottom = 24;
uint8_t ansi_cursor_visible = 1;

void clear_screen(void)
{
    for (size_t i = 0; i < VGA_WIDTH * VGA_HEIGHT; ++i)
        VGA_MEMORY[i] = (uint16_t)((color << 8) | ' ');
    cursor_x = 0;
    cursor_y = 0;
}

static void scroll_screen(void)
{
    for (size_t y = ansi_scroll_top; y < ansi_scroll_bottom; ++y)
        for (size_t x = 0; x < VGA_WIDTH; ++x)
            VGA_MEMORY[y * VGA_WIDTH + x] = VGA_MEMORY[(y + 1) * VGA_WIDTH + x];
    for (size_t x = 0; x < VGA_WIDTH; ++x)
        VGA_MEMORY[ansi_scroll_bottom * VGA_WIDTH + x] = (uint16_t)((color << 8) | ' ');
    cursor_y = ansi_scroll_bottom;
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
            VGA_MEMORY[y * VGA_WIDTH + x] = (uint16_t)((color << 8) | ' ');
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
            VGA_MEMORY[y * VGA_WIDTH + x] = (uint16_t)((color << 8) | ' ');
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

void put_char(char c)
{
    if (pacman_job_current()) { pacman_job_put(c); return; }
    if (console_mirror_to_serial() && !linux_console_batch) {
        unsigned int spins = 1000000;
        while (!(inb(0x3FD) & 0x20) && --spins) { }
        if (spins) outb(0x3F8, (uint8_t)c);
    }
    if (c == '\n' || c == '\r' || c == '\b') linux_wrap_pending = 0;
    if (c == '\n') {
        cursor_x = 0;
        ++cursor_y;
    } else if (c == '\r') {
        cursor_x = 0;
    } else if (c == '\b') {
        if (cursor_x > 0) {
            --cursor_x;
            VGA_MEMORY[cursor_y * VGA_WIDTH + cursor_x] = (uint16_t)((color << 8) | ' ');
        }
    } else {
        if (linux_wrap_pending) {
            linux_wrap_pending = 0;
            cursor_x = 0;
            ++cursor_y;
            if (cursor_y == ansi_scroll_bottom + 1 || cursor_y >= VGA_HEIGHT)
                scroll_screen();
        }
        VGA_MEMORY[cursor_y * VGA_WIDTH + cursor_x] = (uint16_t)((color << 8) | (uint8_t)c);
        if (linux_console_batch && cursor_x + 1 == VGA_WIDTH) linux_wrap_pending = 1;
        else if (++cursor_x == VGA_WIDTH) {
            cursor_x = 0;
            ++cursor_y;
        }
    }
    if (cursor_y == ansi_scroll_bottom + 1 || cursor_y >= VGA_HEIGHT)
        scroll_screen();
    update_hardware_cursor();
    if (!linux_console_batch) gui_terminal_flush(0);
}

void update_hardware_cursor(void)
{
    if (linux_console_batch) return;
    uint16_t position = (uint16_t)(cursor_y * VGA_WIDTH + cursor_x);
    outb(0x3D4, 0x0A);
    uint8_t start = inb(0x3D5);
    outb(0x3D4, 0x0A);
    outb(0x3D5, ansi_cursor_visible ? (uint8_t)(start & ~0x20u) :
                                           (uint8_t)(start | 0x20u));
    outb(0x3D4, 0x0F); outb(0x3D5, (uint8_t)position);
    outb(0x3D4, 0x0E); outb(0x3D5, (uint8_t)(position >> 8));
}

int term_defer_flush;

void maios_python_move_cursor_back(unsigned int count)
{
    while(count--){
        if(cursor_x)cursor_x--;
        else if(cursor_y){cursor_y--;cursor_x=VGA_WIDTH-1;}
    }
}

void maios_python_erase_line_from_cursor(unsigned int count)
{
    size_t x=cursor_x,y=cursor_y;
    while(count--&&y<VGA_HEIGHT){
        VGA_MEMORY[y*VGA_WIDTH+x]=(uint16_t)((color<<8)|' ');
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
    gui_terminal_flush(0);
}
