/* Sequências ANSI/VT100 e UTF-8 escritas pelos programas Linux no console. */
#include "console.h"
#include "gui.h"
#include "scheduler.h"
#include "system.h"

static void ansi_clear_line(size_t from, size_t to)
{
    if (to >= VGA_WIDTH) to = VGA_WIDTH - 1;
    for (size_t x = from; x <= to; ++x)
        VGA_MEMORY[console->y * VGA_WIDTH + x] = (uint16_t)((console->color << 8) | ' ');
}

static void ansi_update_color(void)
{
    static const uint8_t ansi_to_vga[8] = {0, 4, 2, 6, 1, 5, 3, 7};
    uint8_t fg = console->sgr_fg, bg = console->sgr_bg;
    if (console->sgr_bold && fg < 8) fg |= 8;
    if (console->sgr_reverse) { uint8_t swap = fg; fg = bg; bg = swap; }
    if (!gui_fb) { /* VGA text attributes order the colors differently */
        fg = (uint8_t)((fg & 8) | ansi_to_vga[fg & 7]);
        bg = (uint8_t)((bg & 8) | ansi_to_vga[bg & 7]);
    }
    console->color = (uint8_t)(((bg & 15) << 4) | (fg & 15));
}

static uint8_t ansi_color_from_256(unsigned int value)
{
    if (value < 16) return (uint8_t)value;
    if (value >= 232) return value < 238 ? 0 : value < 250 ? 8 : 15;
    value -= 16;
    unsigned int r = value / 36, g = value / 6 % 6, b = value % 6;
    uint8_t index = (uint8_t)((r >= 3 ? 1 : 0) | (g >= 3 ? 2 : 0) | (b >= 3 ? 4 : 0));
    return (uint8_t)(index | ((r >= 4 || g >= 4 || b >= 4) ? 8 : 0));
}

void ansi_reset_attributes(void)
{
    console->sgr_fg = 15; console->sgr_bg = 0; console->sgr_bold = 0; console->sgr_reverse = 0;
    console->color = VGA_COLOR;
}

static void ansi_apply_sgr(void)
{
    size_t count = (size_t)console->ansi_param_index + 1;
    for (size_t i = 0; i < count; ++i) {
        unsigned int p = console->ansi_params[i];
        if (p == 0) { console->sgr_fg = 15; console->sgr_bg = 0; console->sgr_bold = 0; console->sgr_reverse = 0; }
        else if (p == 1) console->sgr_bold = 1;
        else if (p == 22) console->sgr_bold = 0;
        else if (p == 7) console->sgr_reverse = 1;
        else if (p == 27) console->sgr_reverse = 0;
        else if (p >= 30 && p <= 37) console->sgr_fg = (uint8_t)(p - 30);
        else if (p == 39) console->sgr_fg = 15;
        else if (p >= 40 && p <= 47) console->sgr_bg = (uint8_t)(p - 40);
        else if (p == 49) console->sgr_bg = 0;
        else if (p >= 90 && p <= 97) console->sgr_fg = (uint8_t)(p - 90 + 8);
        else if (p >= 100 && p <= 107) console->sgr_bg = (uint8_t)(p - 100 + 8);
        else if ((p == 38 || p == 48) && i + 2 < count && console->ansi_params[i + 1] == 5) {
            uint8_t value = ansi_color_from_256(console->ansi_params[i + 2]);
            if (p == 38) console->sgr_fg = value; else console->sgr_bg = value;
            i += 2;
        }
    }
    ansi_update_color();
}

static size_t reply_number(char *text, size_t value)
{
    char digits[10];
    size_t count = 0, length = 0;
    do { digits[count++] = (char)('0' + value % 10u); value /= 10u; } while (value && count < sizeof(digits));
    while (count) text[length++] = digits[--count];
    return length;
}

/* CSI n: "ESC[6n" asks where the cursor is (reline in irb depends on it),
 * "ESC[5n" whether the terminal is fine. The answer goes to the program's input,
 * as a terminal would send it back. */
static void console_device_status(unsigned int request)
{
    char text[32] = "\033[0n";
    size_t length = 4;
    if (request == 6) {
        length = 2 + reply_number(text + 2, console->y + 1u);
        text[length++] = ';';
        length += reply_number(text + length, console->x + 1u);
        text[length++] = 'R';
    }
    linux_console_reply((unsigned int)(console - consoles), text, length);
}

static void ansi_finish_csi(char final)
{
    unsigned int first = console->ansi_params[0] ? console->ansi_params[0] : 1;
    switch (final) {
    case 'A': console->y = first > console->y ? 0 : console->y - first; break;
    case 'B': console->y += first; if (console->y >= VGA_HEIGHT) console->y = VGA_HEIGHT - 1; break;
    case 'C': console->x += first; if (console->x >= VGA_WIDTH) console->x = VGA_WIDTH - 1; break;
    case 'D': console->x = first > console->x ? 0 : console->x - first; break;
    case 'H': case 'f':
        console->y = console->ansi_params[0] ? console->ansi_params[0] - 1 : 0;
        console->x = console->ansi_params[1] ? console->ansi_params[1] - 1 : 0;
        if (console->y >= VGA_HEIGHT) console->y = VGA_HEIGHT - 1;
        if (console->x >= VGA_WIDTH) console->x = VGA_WIDTH - 1;
        break;
    case 'G': case '`':
        console->x = first > VGA_WIDTH ? VGA_WIDTH - 1 : first - 1;
        break;
    case 'd':
        console->y = first > VGA_HEIGHT ? VGA_HEIGHT - 1 : first - 1;
        break;
    case 'a': console->x += first; if (console->x >= VGA_WIDTH) console->x = VGA_WIDTH - 1; break;
    case 'e': console->y += first; if (console->y >= VGA_HEIGHT) console->y = VGA_HEIGHT - 1; break;
    case 'E':
        console->x = 0; console->y += first;
        if (console->y >= VGA_HEIGHT) console->y = VGA_HEIGHT - 1;
        break;
    case 'F':
        console->x = 0; console->y = first > console->y ? 0 : console->y - first;
        break;
    case '@': {
        size_t count = first;
        if (count > VGA_WIDTH - console->x) count = VGA_WIDTH - console->x;
        for (size_t x = VGA_WIDTH; x-- > console->x + count;)
            VGA_MEMORY[console->y * VGA_WIDTH + x] = VGA_MEMORY[console->y * VGA_WIDTH + x - count];
        for (size_t x = console->x; x < console->x + count; ++x)
            VGA_MEMORY[console->y * VGA_WIDTH + x] = (uint16_t)((console->color << 8) | ' ');
        break;
    }
    case 'P': {
        size_t count = first;
        if (count > VGA_WIDTH - console->x) count = VGA_WIDTH - console->x;
        for (size_t x = console->x; x + count < VGA_WIDTH; ++x)
            VGA_MEMORY[console->y * VGA_WIDTH + x] = VGA_MEMORY[console->y * VGA_WIDTH + x + count];
        for (size_t x = VGA_WIDTH - count; x < VGA_WIDTH; ++x)
            VGA_MEMORY[console->y * VGA_WIDTH + x] = (uint16_t)((console->color << 8) | ' ');
        break;
    }
    case 'X': {
        size_t end = console->x + first;
        if (end > VGA_WIDTH) end = VGA_WIDTH;
        ansi_clear_line(console->x, end - 1);
        break;
    }
    case 'J':
        if (console->ansi_params[0] == 2 || console->ansi_params[0] == 3) {
            for (size_t i = 0; i < VGA_WIDTH * VGA_HEIGHT; ++i)
                VGA_MEMORY[i] = (uint16_t)((console->color << 8) | ' ');
        }
        else if (console->ansi_params[0] == 0) {
            ansi_clear_line(console->x, VGA_WIDTH - 1);
            for (size_t y = console->y + 1; y < VGA_HEIGHT; ++y)
                for (size_t x = 0; x < VGA_WIDTH; ++x)
                    VGA_MEMORY[y * VGA_WIDTH + x] = (uint16_t)((console->color << 8) | ' ');
        } else if (console->ansi_params[0] == 1) {
            for (size_t y = 0; y < console->y; ++y)
                for (size_t x = 0; x < VGA_WIDTH; ++x)
                    VGA_MEMORY[y * VGA_WIDTH + x] = (uint16_t)((console->color << 8) | ' ');
            ansi_clear_line(0, console->x);
        }
        break;
    case 'K':
        if (console->ansi_params[0] == 0) ansi_clear_line(console->x, VGA_WIDTH - 1);
        else if (console->ansi_params[0] == 1) ansi_clear_line(0, console->x);
        else if (console->ansi_params[0] == 2) ansi_clear_line(0, VGA_WIDTH - 1);
        break;
    case 'r':
        console->scroll_top = console->ansi_params[0] ? console->ansi_params[0] - 1 : 0;
        console->scroll_bottom = console->ansi_params[1] ? (size_t)console->ansi_params[1] - 1 : VGA_HEIGHT - 1;
        if (console->scroll_top >= VGA_HEIGHT || console->scroll_bottom >= VGA_HEIGHT ||
            console->scroll_top >= console->scroll_bottom) {
            console->scroll_top = 0;
            console->scroll_bottom = VGA_HEIGHT - 1;
        }
        console->x = 0; console->y = console->scroll_top;
        break;
    case 'S': scroll_region_up(console->scroll_top, console->scroll_bottom, first); break;
    case 'T': scroll_region_down(console->scroll_top, console->scroll_bottom, first); break;
    case 'L': scroll_region_down(console->y, console->scroll_bottom, first); break;
    case 'M': scroll_region_up(console->y, console->scroll_bottom, first); break;
    case 's': console->saved_x = (uint16_t)console->x; console->saved_y = (uint16_t)console->y; break;
    case 'u': console->x = console->saved_x; console->y = console->saved_y; break;
    case 'h': case 'l':
        if (console->ansi_private && console->ansi_params[0] == 1)
            console->application_cursor_keys = final == 'h';
        if (console->ansi_private && console->ansi_params[0] == 2004) console->bracketed_paste = final == 'h';
        if (console->ansi_private && console->ansi_params[0] == 25) console->cursor_visible = final == 'h';
        if (console->ansi_private && (console->ansi_params[0] == 47 || console->ansi_params[0] == 1047 ||
                             console->ansi_params[0] == 1049)) {
            if (final == 'h' && !console->alt_screen) {
                for (size_t i = 0; i < VGA_WIDTH * VGA_HEIGHT; ++i)
                    console->primary.cells[i] = VGA_MEMORY[i];
                console->primary.x = console->x;
                console->primary.y = console->y;
                console->primary.cursor_visible = console->cursor_visible;
                console->primary.top = console->scroll_top;
                console->primary.bottom = console->scroll_bottom;
                console->alt_screen = 1;
                console->scroll_top = 0;
                console->scroll_bottom = VGA_HEIGHT - 1;
                clear_screen();
            } else if (final == 'l' && console->alt_screen) {
                for (size_t i = 0; i < VGA_WIDTH * VGA_HEIGHT; ++i)
                    VGA_MEMORY[i] = console->primary.cells[i];
                console->x = console->primary.x;
                console->y = console->primary.y;
                console->cursor_visible = console->primary.cursor_visible;
                console->scroll_top = console->primary.top;
                console->scroll_bottom = console->primary.bottom;
                console->alt_screen = 0;
            }
        }
        break;
    case 'm': ansi_apply_sgr(); break;
    case 'n':
        if (!console->ansi_private && (console->ansi_params[0] == 5 || console->ansi_params[0] == 6)) console_device_status(console->ansi_params[0]);
        break;
    default: break;
    }
    update_hardware_cursor();
}

/* Closest glyph in the Latin-1 terminal font for a Unicode code point. */
static char linux_console_glyph(uint32_t code)
{
    if (code >= 0xA0 && code <= 0xFF) return (char)code;
    if (code == 0x2018 || code == 0x2019 || code == 0x201A) return '\'';
    if (code == 0x201C || code == 0x201D || code == 0x201E) return '"';
    if (code >= 0x2010 && code <= 0x2015) return '-';
    if (code == 0x2022 || code == 0x00B7 || code == 0x2219) return '*';
    if (code == 0x2026) return '.';
    if (code == 0x2192 || code == 0x25B6 || code == 0x276F) return '>';
    if (code == 0x2190 || code == 0x25C0) return '<';
    if (code >= 0x2500 && code <= 0x257F) { /* box drawing */
        static const char lines[] = "--||--||--||++++++++++++++++++++++++++++++++++++++++++++++++++++";
        if (code < 0x2500 + sizeof(lines) - 1) return lines[code - 0x2500];
        if (code >= 0x2550 && code <= 0x2551) return code == 0x2550 ? '=' : '|';
        return '+';
    }
    if (code >= 0x2580 && code <= 0x259F) return '#'; /* blocks */
    return '?';
}

/* Linux programs write UTF-8; decode it before it reaches the cell grid. */
static void linux_console_put_utf8(unsigned char c)
{
    if (c >= 0x80 && c < 0xC0 && console->utf8_need) {
        console->utf8_value = (console->utf8_value << 6) | (c & 0x3Fu);
        if (--console->utf8_need == 0) put_char(linux_console_glyph(console->utf8_value));
        return;
    }
    if (console->utf8_need) { console->utf8_need = 0; put_char('?'); }
    if (c < 0x20 || c == 0x7f) {
        /* C0 controls move the cursor or do nothing; they never take a cell.
         * ncurses sends SI/SO (character sets) after every attribute change. */
        if (c == '\n' || c == '\r' || c == '\b') put_char((char)c);
        else if (c == 0x0b || c == 0x0c) put_char('\n');
        else if (c == '\t') {
            console->wrap_pending = 0;
            console->x = (console->x + 8u) & ~(size_t)7;
            if (console->x >= VGA_WIDTH) console->x = VGA_WIDTH - 1;
            update_hardware_cursor();
        }
        return;
    }
    if (c < 0x80) put_char((char)c);
    else if (c >= 0xC2 && c < 0xE0) { console->utf8_value = c & 0x1Fu; console->utf8_need = 1; }
    else if (c >= 0xE0 && c < 0xF0) { console->utf8_value = c & 0x0Fu; console->utf8_need = 2; }
    else if (c >= 0xF0 && c < 0xF5) { console->utf8_value = c & 0x07u; console->utf8_need = 3; }
    else put_char('?');
}

static void linux_console_emit(char c)
{
    if (console->ansi_state == 3) { /* consume a character-set designation after ESC ( / ) */
        console->ansi_state = 0;
        return;
    }
    if (console->ansi_state == 4) { /* consume OSC/DCS/APC/PM strings until BEL or ST */
        if (c == 0x07) { console->ansi_state = 0; console->ansi_string_escape = 0; }
        else if (console->ansi_string_escape && c == '\\') {
            console->ansi_state = 0; console->ansi_string_escape = 0;
        } else console->ansi_string_escape = c == 0x1b;
        return;
    }
    if (console->ansi_state == 1) {
        console->ansi_state = 0;
        if (c == '[') {
            console->ansi_state = 2;
            console->ansi_private = 0; console->ansi_param_index = 0;
            for (size_t i = 0; i < 4; ++i) console->ansi_params[i] = 0;
        } else if (c == '(' || c == ')' || c == '*' || c == '+' || c == '#') {
            console->ansi_state = 3;
        } else if (c == ']' || c == 'P' || c == '^' || c == '_') {
            console->ansi_state = 4;
            console->ansi_string_escape = 0;
        } else if (c == '7') {
            console->saved_x = (uint16_t)console->x;
            console->saved_y = (uint16_t)console->y;
        } else if (c == '8') {
            console->x = console->saved_x < VGA_WIDTH ? console->saved_x : VGA_WIDTH - 1;
            console->y = console->saved_y < VGA_HEIGHT ? console->saved_y : VGA_HEIGHT - 1;
            update_hardware_cursor();
        } else if (c == 'D') {
            if (console->y == console->scroll_bottom) scroll_region_up(console->scroll_top, console->scroll_bottom, 1);
            else if (console->y + 1 < VGA_HEIGHT) ++console->y;
            update_hardware_cursor();
        } else if (c == 'M') {
            if (console->y == console->scroll_top) scroll_region_down(console->scroll_top, console->scroll_bottom, 1);
            else if (console->y) --console->y;
            update_hardware_cursor();
        } else if (c == 'E') {
            console->x = 0;
            if (console->y == console->scroll_bottom) scroll_region_up(console->scroll_top, console->scroll_bottom, 1);
            else if (console->y + 1 < VGA_HEIGHT) ++console->y;
            update_hardware_cursor();
        }
        return;
    }
    if (console->ansi_state == 2) {
        if (c == '?' && console->ansi_param_index == 0 && console->ansi_params[0] == 0) {
            console->ansi_private = 1; return;
        }
        if (c >= '0' && c <= '9') {
            unsigned value = console->ansi_params[console->ansi_param_index] * 10u + (unsigned)(c - '0');
            console->ansi_params[console->ansi_param_index] = value > 9999 ? 9999 : (uint16_t)value;
            return;
        }
        if (c == ';' || c == ':') {
            if (console->ansi_param_index < 3) ++console->ansi_param_index;
            return;
        }
        if ((unsigned char)c >= 0x20 && (unsigned char)c <= 0x2f) return;
        ansi_finish_csi(c);
        console->ansi_state = 0;
        return;
    }
    if (c == 0x1b) { console->ansi_state = 1; console->wrap_pending = 0; }
    else linux_console_put_utf8((unsigned char)c);
}

/* Para os scripts do pacman, cuja saída é texto simples (Latin-1): tira as sequências de escape e converte o UTF-8. */
static void capture_byte(void (*put)(char), uint8_t byte)
{
    static uint8_t escape, need, lead;
    if (escape == 1) { escape = byte == '[' ? 2 : 0; return; }
    if (escape == 2) { if (byte >= 0x40 && byte <= 0x7e) escape = 0; return; }
    if (need && (byte & 0xc0) == 0x80) {
        if (--need == 0) put(lead == 0xc2 || lead == 0xc3 ? (char)(lead << 6 | (byte & 0x3f)) : '?');
        return;
    }
    need = 0;
    if (byte == 0x1b) escape = 1;
    else if (byte >= 0xc0) { lead = byte; need = byte >= 0xf0 ? 3 : byte >= 0xe0 ? 2 : 1; }
    else if (byte < 0x80 && (byte >= 0x20 || byte == '\n' || byte == '\t' || byte == '\r' || byte == '\b'))
        put((char)byte);
}

extern void maios_debug_write(const char *text, size_t length);

void maios_console_write(unsigned int number, const char *text, size_t length)
{
    if (number == LINUX_CONSOLE_CAPTURE)
        for (size_t i = 0; i < length; ++i) capture_byte(pacman_job_put, (uint8_t)text[i]);
    if (number >= LINUX_CONSOLES) return;
    console_enter();
    console_t *previous = console_select(&consoles[number]);
    uint8_t batch = linux_console_batch;
    linux_console_batch = 1;
    for (size_t i = 0; i < length; ++i) linux_console_emit(text[i]);
    linux_console_batch = batch;
    console->dirty = 1;
    update_hardware_cursor();
    (void)console_select(previous);
    console_leave();
    /* Keep the host's stdio terminal synchronized with Vim's ANSI output.
       The VGA parser consumes control sequences, so put_char cannot mirror
       them while it renders the same output locally. */
    if (!number && console_mirror_to_serial()) maios_debug_write(text, length);
}

void maios_console_size(unsigned int number, unsigned short *rows, unsigned short *cols)
{
    *rows = number < LINUX_CONSOLES ? (unsigned short)consoles[number].rows : 25;
    *cols = number < LINUX_CONSOLES ? (unsigned short)consoles[number].cols : 80;
}

/* Avisos do kernel: no terminal do programa que os causou. */
void maios_linux_console_write(const char *text, size_t length)
{
    unsigned int number = linux_task_console(task_current_id());
    maios_console_write(number == LINUX_CONSOLE_NONE ? (unsigned int)(console - consoles) : number, text, length);
}

void console_reset(void)
{
    console_enter();
    if (console->alt_screen) {
        for (size_t i = 0; i < VGA_WIDTH * VGA_HEIGHT; ++i)
            VGA_MEMORY[i] = console->primary.cells[i];
        console->x = console->primary.x;
        console->y = console->primary.y;
        console->alt_screen = 0;
    }
    console->ansi_state = 0;
    console->ansi_string_escape = 0;
    console->wrap_pending = 0;
    console->application_cursor_keys = 0;
    console->bracketed_paste = 0;
    console->utf8_need = 0;
    ansi_reset_attributes();
    console->cursor_visible = 1;
    console->scroll_top = 0;
    console->scroll_bottom = VGA_HEIGHT - 1;
    console->dirty = 1;
    update_hardware_cursor();
    console_leave();
}
