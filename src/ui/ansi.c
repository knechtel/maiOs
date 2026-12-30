/* Sequências ANSI/VT100 e UTF-8 escritas pelos programas Linux no console. */
#include "console.h"
#include "gui.h"
#include "io.h"

uint8_t linux_console_echo = 1;
static uint8_t ansi_state, ansi_private, ansi_param_count, ansi_param_index;
uint8_t linux_application_cursor_keys;
uint8_t linux_bracketed_paste;
static uint8_t ansi_string_escape;
uint16_t saved_cursor_x, saved_cursor_y;
static uint16_t ansi_params[4];
uint8_t sgr_fg = 15, sgr_bg, sgr_bold, sgr_reverse; /* ANSI color indexes */
static uint16_t linux_primary_screen[TERM_MAX_COLS * TERM_MAX_ROWS];
static size_t linux_primary_cursor_x, linux_primary_cursor_y;
static size_t linux_primary_scroll_top, linux_primary_scroll_bottom = 24;
uint8_t linux_alt_screen_active;
static uint8_t linux_primary_cursor_visible = 1;

static void ansi_clear_line(size_t from, size_t to)
{
    if (to >= VGA_WIDTH) to = VGA_WIDTH - 1;
    for (size_t x = from; x <= to; ++x)
        VGA_MEMORY[cursor_y * VGA_WIDTH + x] = (uint16_t)((color << 8) | ' ');
}

static void ansi_update_color(void)
{
    static const uint8_t ansi_to_vga[8] = {0, 4, 2, 6, 1, 5, 3, 7};
    uint8_t fg = sgr_fg, bg = sgr_bg;
    if (sgr_bold && fg < 8) fg |= 8;
    if (sgr_reverse) { uint8_t swap = fg; fg = bg; bg = swap; }
    if (!gui_fb) { /* VGA text attributes order the colors differently */
        fg = (uint8_t)((fg & 8) | ansi_to_vga[fg & 7]);
        bg = (uint8_t)((bg & 8) | ansi_to_vga[bg & 7]);
    }
    color = (uint8_t)(((bg & 15) << 4) | (fg & 15));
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
    sgr_fg = 15; sgr_bg = 0; sgr_bold = 0; sgr_reverse = 0;
    color = VGA_COLOR;
}

static void ansi_apply_sgr(void)
{
    size_t count = (size_t)ansi_param_index + 1;
    for (size_t i = 0; i < count; ++i) {
        unsigned int p = ansi_params[i];
        if (p == 0) { sgr_fg = 15; sgr_bg = 0; sgr_bold = 0; sgr_reverse = 0; }
        else if (p == 1) sgr_bold = 1;
        else if (p == 22) sgr_bold = 0;
        else if (p == 7) sgr_reverse = 1;
        else if (p == 27) sgr_reverse = 0;
        else if (p >= 30 && p <= 37) sgr_fg = (uint8_t)(p - 30);
        else if (p == 39) sgr_fg = 15;
        else if (p >= 40 && p <= 47) sgr_bg = (uint8_t)(p - 40);
        else if (p == 49) sgr_bg = 0;
        else if (p >= 90 && p <= 97) sgr_fg = (uint8_t)(p - 90 + 8);
        else if (p >= 100 && p <= 107) sgr_bg = (uint8_t)(p - 100 + 8);
        else if ((p == 38 || p == 48) && i + 2 < count && ansi_params[i + 1] == 5) {
            uint8_t value = ansi_color_from_256(ansi_params[i + 2]);
            if (p == 38) sgr_fg = value; else sgr_bg = value;
            i += 2;
        }
    }
    ansi_update_color();
}

/* Answers a program queries with (cursor position, status) wait here and
 * are read before the keyboard, as a terminal would send them back. */
char console_reply[24];
size_t console_reply_offset, console_reply_length;

static void console_reply_number(unsigned int value)
{
    char digits[10];
    size_t count = 0;
    do { digits[count++] = (char)('0' + value % 10u); value /= 10u; } while (value && count < sizeof(digits));
    while (count && console_reply_length < sizeof(console_reply)) console_reply[console_reply_length++] = digits[--count];
}

/* CSI n: "ESC[6n" asks where the cursor is (reline in irb depends on it),
 * "ESC[5n" whether the terminal is fine. */
static void console_device_status(unsigned int request)
{
    if (!linux_process_active || maios_background_ssh_context()) return;
    if (console_reply_offset >= console_reply_length) console_reply_offset = console_reply_length = 0;
    if (console_reply_length + 12 > sizeof(console_reply)) return;
    console_reply[console_reply_length++] = 0x1b;
    console_reply[console_reply_length++] = '[';
    if (request == 5) {
        console_reply[console_reply_length++] = '0';
        console_reply[console_reply_length++] = 'n';
        return;
    }
    console_reply_number((unsigned int)cursor_y + 1u);
    console_reply[console_reply_length++] = ';';
    console_reply_number((unsigned int)cursor_x + 1u);
    console_reply[console_reply_length++] = 'R';
}

static void ansi_finish_csi(char final)
{
    unsigned int first = ansi_params[0] ? ansi_params[0] : 1;
    switch (final) {
    case 'A': cursor_y = first > cursor_y ? 0 : cursor_y - first; break;
    case 'B': cursor_y += first; if (cursor_y >= VGA_HEIGHT) cursor_y = VGA_HEIGHT - 1; break;
    case 'C': cursor_x += first; if (cursor_x >= VGA_WIDTH) cursor_x = VGA_WIDTH - 1; break;
    case 'D': cursor_x = first > cursor_x ? 0 : cursor_x - first; break;
    case 'H': case 'f':
        cursor_y = ansi_params[0] ? ansi_params[0] - 1 : 0;
        cursor_x = ansi_params[1] ? ansi_params[1] - 1 : 0;
        if (cursor_y >= VGA_HEIGHT) cursor_y = VGA_HEIGHT - 1;
        if (cursor_x >= VGA_WIDTH) cursor_x = VGA_WIDTH - 1;
        break;
    case 'G': case '`':
        cursor_x = first > VGA_WIDTH ? VGA_WIDTH - 1 : first - 1;
        break;
    case 'd':
        cursor_y = first > VGA_HEIGHT ? VGA_HEIGHT - 1 : first - 1;
        break;
    case 'a': cursor_x += first; if (cursor_x >= VGA_WIDTH) cursor_x = VGA_WIDTH - 1; break;
    case 'e': cursor_y += first; if (cursor_y >= VGA_HEIGHT) cursor_y = VGA_HEIGHT - 1; break;
    case 'E':
        cursor_x = 0; cursor_y += first;
        if (cursor_y >= VGA_HEIGHT) cursor_y = VGA_HEIGHT - 1;
        break;
    case 'F':
        cursor_x = 0; cursor_y = first > cursor_y ? 0 : cursor_y - first;
        break;
    case '@': {
        size_t count = first;
        if (count > VGA_WIDTH - cursor_x) count = VGA_WIDTH - cursor_x;
        for (size_t x = VGA_WIDTH; x-- > cursor_x + count;)
            VGA_MEMORY[cursor_y * VGA_WIDTH + x] = VGA_MEMORY[cursor_y * VGA_WIDTH + x - count];
        for (size_t x = cursor_x; x < cursor_x + count; ++x)
            VGA_MEMORY[cursor_y * VGA_WIDTH + x] = (uint16_t)((color << 8) | ' ');
        break;
    }
    case 'P': {
        size_t count = first;
        if (count > VGA_WIDTH - cursor_x) count = VGA_WIDTH - cursor_x;
        for (size_t x = cursor_x; x + count < VGA_WIDTH; ++x)
            VGA_MEMORY[cursor_y * VGA_WIDTH + x] = VGA_MEMORY[cursor_y * VGA_WIDTH + x + count];
        for (size_t x = VGA_WIDTH - count; x < VGA_WIDTH; ++x)
            VGA_MEMORY[cursor_y * VGA_WIDTH + x] = (uint16_t)((color << 8) | ' ');
        break;
    }
    case 'X': {
        size_t end = cursor_x + first;
        if (end > VGA_WIDTH) end = VGA_WIDTH;
        ansi_clear_line(cursor_x, end - 1);
        break;
    }
    case 'J':
        if (ansi_params[0] == 2 || ansi_params[0] == 3) {
            for (size_t i = 0; i < VGA_WIDTH * VGA_HEIGHT; ++i)
                VGA_MEMORY[i] = (uint16_t)((color << 8) | ' ');
        }
        else if (ansi_params[0] == 0) {
            ansi_clear_line(cursor_x, VGA_WIDTH - 1);
            for (size_t y = cursor_y + 1; y < VGA_HEIGHT; ++y)
                for (size_t x = 0; x < VGA_WIDTH; ++x)
                    VGA_MEMORY[y * VGA_WIDTH + x] = (uint16_t)((color << 8) | ' ');
        } else if (ansi_params[0] == 1) {
            for (size_t y = 0; y < cursor_y; ++y)
                for (size_t x = 0; x < VGA_WIDTH; ++x)
                    VGA_MEMORY[y * VGA_WIDTH + x] = (uint16_t)((color << 8) | ' ');
            ansi_clear_line(0, cursor_x);
        }
        break;
    case 'K':
        if (ansi_params[0] == 0) ansi_clear_line(cursor_x, VGA_WIDTH - 1);
        else if (ansi_params[0] == 1) ansi_clear_line(0, cursor_x);
        else if (ansi_params[0] == 2) ansi_clear_line(0, VGA_WIDTH - 1);
        break;
    case 'r':
        ansi_scroll_top = ansi_params[0] ? ansi_params[0] - 1 : 0;
        ansi_scroll_bottom = ansi_params[1] ? (size_t)ansi_params[1] - 1 : VGA_HEIGHT - 1;
        if (ansi_scroll_top >= VGA_HEIGHT || ansi_scroll_bottom >= VGA_HEIGHT ||
            ansi_scroll_top >= ansi_scroll_bottom) {
            ansi_scroll_top = 0;
            ansi_scroll_bottom = VGA_HEIGHT - 1;
        }
        cursor_x = 0; cursor_y = ansi_scroll_top;
        break;
    case 'S': scroll_region_up(ansi_scroll_top, ansi_scroll_bottom, first); break;
    case 'T': scroll_region_down(ansi_scroll_top, ansi_scroll_bottom, first); break;
    case 'L': scroll_region_down(cursor_y, ansi_scroll_bottom, first); break;
    case 'M': scroll_region_up(cursor_y, ansi_scroll_bottom, first); break;
    case 's': saved_cursor_x = (uint16_t)cursor_x; saved_cursor_y = (uint16_t)cursor_y; break;
    case 'u': cursor_x = saved_cursor_x; cursor_y = saved_cursor_y; break;
    case 'h': case 'l':
        if (ansi_private && ansi_params[0] == 1)
            linux_application_cursor_keys = final == 'h';
        if (ansi_private && ansi_params[0] == 2004) linux_bracketed_paste = final == 'h';
        if (ansi_private && ansi_params[0] == 25) ansi_cursor_visible = final == 'h';
        if (ansi_private && (ansi_params[0] == 47 || ansi_params[0] == 1047 ||
                             ansi_params[0] == 1049)) {
            if (final == 'h' && !linux_alt_screen_active) {
                for (size_t i = 0; i < VGA_WIDTH * VGA_HEIGHT; ++i)
                    linux_primary_screen[i] = VGA_MEMORY[i];
                linux_primary_cursor_x = cursor_x;
                linux_primary_cursor_y = cursor_y;
                linux_primary_cursor_visible = ansi_cursor_visible;
                linux_primary_scroll_top = ansi_scroll_top;
                linux_primary_scroll_bottom = ansi_scroll_bottom;
                linux_alt_screen_active = 1;
                ansi_scroll_top = 0;
                ansi_scroll_bottom = VGA_HEIGHT - 1;
                clear_screen();
            } else if (final == 'l' && linux_alt_screen_active) {
                for (size_t i = 0; i < VGA_WIDTH * VGA_HEIGHT; ++i)
                    VGA_MEMORY[i] = linux_primary_screen[i];
                cursor_x = linux_primary_cursor_x;
                cursor_y = linux_primary_cursor_y;
                ansi_cursor_visible = linux_primary_cursor_visible;
                ansi_scroll_top = linux_primary_scroll_top;
                ansi_scroll_bottom = linux_primary_scroll_bottom;
                linux_alt_screen_active = 0;
            }
        }
        break;
    case 'm': ansi_apply_sgr(); break;
    case 'n':
        if (!ansi_private && (ansi_params[0] == 5 || ansi_params[0] == 6)) console_device_status(ansi_params[0]);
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
static uint32_t linux_utf8_value;
static uint8_t linux_utf8_need;

static void linux_console_put_utf8(unsigned char c)
{
    if (c >= 0x80 && c < 0xC0 && linux_utf8_need) {
        linux_utf8_value = (linux_utf8_value << 6) | (c & 0x3Fu);
        if (--linux_utf8_need == 0) put_char(linux_console_glyph(linux_utf8_value));
        return;
    }
    if (linux_utf8_need) { linux_utf8_need = 0; put_char('?'); }
    if (c < 0x20 || c == 0x7f) {
        /* C0 controls move the cursor or do nothing; they never take a cell.
         * ncurses sends SI/SO (character sets) after every attribute change. */
        if (c == '\n' || c == '\r' || c == '\b') put_char((char)c);
        else if (c == 0x0b || c == 0x0c) put_char('\n');
        else if (c == '\t') {
            linux_wrap_pending = 0;
            cursor_x = (cursor_x + 8u) & ~(size_t)7;
            if (cursor_x >= VGA_WIDTH) cursor_x = VGA_WIDTH - 1;
            update_hardware_cursor();
        }
        return;
    }
    if (c < 0x80) put_char((char)c);
    else if (c >= 0xC2 && c < 0xE0) { linux_utf8_value = c & 0x1Fu; linux_utf8_need = 1; }
    else if (c >= 0xE0 && c < 0xF0) { linux_utf8_value = c & 0x0Fu; linux_utf8_need = 2; }
    else if (c >= 0xF0 && c < 0xF5) { linux_utf8_value = c & 0x07u; linux_utf8_need = 3; }
    else put_char('?');
}

static void linux_console_emit(char c)
{
    if (ansi_state == 3) { /* consume a character-set designation after ESC ( / ) */
        ansi_state = 0;
        return;
    }
    if (ansi_state == 4) { /* consume OSC/DCS/APC/PM strings until BEL or ST */
        if (c == 0x07) { ansi_state = 0; ansi_string_escape = 0; }
        else if (ansi_string_escape && c == '\\') {
            ansi_state = 0; ansi_string_escape = 0;
        } else ansi_string_escape = c == 0x1b;
        return;
    }
    if (ansi_state == 1) {
        ansi_state = 0;
        if (c == '[') {
            ansi_state = 2;
            ansi_private = 0; ansi_param_count = 1; ansi_param_index = 0;
            for (size_t i = 0; i < 4; ++i) ansi_params[i] = 0;
        } else if (c == '(' || c == ')' || c == '*' || c == '+' || c == '#') {
            ansi_state = 3;
        } else if (c == ']' || c == 'P' || c == '^' || c == '_') {
            ansi_state = 4;
            ansi_string_escape = 0;
        } else if (c == '7') {
            saved_cursor_x = (uint16_t)cursor_x;
            saved_cursor_y = (uint16_t)cursor_y;
        } else if (c == '8') {
            cursor_x = saved_cursor_x < VGA_WIDTH ? saved_cursor_x : VGA_WIDTH - 1;
            cursor_y = saved_cursor_y < VGA_HEIGHT ? saved_cursor_y : VGA_HEIGHT - 1;
            update_hardware_cursor();
        } else if (c == 'D') {
            if (cursor_y == ansi_scroll_bottom) scroll_region_up(ansi_scroll_top, ansi_scroll_bottom, 1);
            else if (cursor_y + 1 < VGA_HEIGHT) ++cursor_y;
            update_hardware_cursor();
        } else if (c == 'M') {
            if (cursor_y == ansi_scroll_top) scroll_region_down(ansi_scroll_top, ansi_scroll_bottom, 1);
            else if (cursor_y) --cursor_y;
            update_hardware_cursor();
        } else if (c == 'E') {
            cursor_x = 0;
            if (cursor_y == ansi_scroll_bottom) scroll_region_up(ansi_scroll_top, ansi_scroll_bottom, 1);
            else if (cursor_y + 1 < VGA_HEIGHT) ++cursor_y;
            update_hardware_cursor();
        }
        return;
    }
    if (ansi_state == 2) {
        if (c == '?' && ansi_param_index == 0 && ansi_params[0] == 0) {
            ansi_private = 1; return;
        }
        if (c >= '0' && c <= '9') {
            unsigned value = ansi_params[ansi_param_index] * 10u + (unsigned)(c - '0');
            ansi_params[ansi_param_index] = value > 9999 ? 9999 : (uint16_t)value;
            return;
        }
        if (c == ';' || c == ':') {
            if (ansi_param_index < 3) ++ansi_param_index;
            return;
        }
        if ((unsigned char)c >= 0x20 && (unsigned char)c <= 0x2f) return;
        ansi_finish_csi(c);
        ansi_state = 0;
        return;
    }
    if (c == 0x1b) { ansi_state = 1; linux_wrap_pending = 0; }
    else linux_console_put_utf8((unsigned char)c);
}

void (*volatile linux_console_capture)(char c);

/* Tira as sequências de escape e converte o UTF-8. */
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

void maios_linux_console_write(const char *text, size_t length)
{
    if (maios_background_ssh_context()) return;
    void (*capture)(char) = linux_console_capture;
    if (capture) {
        for (size_t i = 0; i < length; ++i) capture_byte(capture, (uint8_t)text[i]);
        return;
    }
    linux_console_batch = 1;
    for (size_t i = 0; i < length; ++i) linux_console_emit(text[i]);
    linux_console_batch = 0;
    update_hardware_cursor();
    gui_terminal_flush(0);
    /* Keep the host's stdio terminal synchronized with Vim's ANSI output.
       The VGA parser consumes control sequences, so put_char cannot mirror
       them while it renders the same output locally. */
    if (console_mirror_to_serial()) {
        for (size_t i = 0; i < length; ++i) {
            unsigned int spins = 1000000;
            while (!(inb(0x3FD) & 0x20) && --spins) { }
            if (spins) outb(0x3F8, (uint8_t)text[i]);
        }
    }
}

void maios_linux_console_set_echo(int enabled)
{
    if (maios_background_ssh_context() || linux_console_capture) return;
    linux_console_echo = enabled != 0;
}

void maios_linux_console_reset(void)
{
    if (maios_background_ssh_context() || linux_console_capture) return;
    if (linux_alt_screen_active) {
        for (size_t i = 0; i < VGA_WIDTH * VGA_HEIGHT; ++i)
            VGA_MEMORY[i] = linux_primary_screen[i];
        cursor_x = linux_primary_cursor_x;
        cursor_y = linux_primary_cursor_y;
        ansi_cursor_visible = linux_primary_cursor_visible;
        ansi_scroll_top = linux_primary_scroll_top;
        ansi_scroll_bottom = linux_primary_scroll_bottom;
        linux_alt_screen_active = 0;
    }
    ansi_state = 0;
    ansi_string_escape = 0;
    linux_wrap_pending = 0;
    linux_application_cursor_keys = 0;
    linux_bracketed_paste = 0;
    keyboard_paste_stop();
    linux_utf8_need = 0;
    ansi_reset_attributes();
    ansi_cursor_visible = 1;
    ansi_scroll_top = 0;
    ansi_scroll_bottom = VGA_HEIGHT - 1;
    linux_console_echo = 1;
    linux_process_active = 0;
    console_reply_offset = console_reply_length = 0;
    update_hardware_cursor();
}
