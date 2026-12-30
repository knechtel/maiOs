/* Console de texto e teclado. */
#ifndef MAIOS_CONSOLE_H
#define MAIOS_CONSOLE_H

#include <stddef.h>
#include <stdint.h>

/* Character grid of the console. Without a framebuffer it is the VGA text
 * buffer (80x25); on the desktop it is a RAM grid sized to the terminal
 * window, so full-screen programs such as Vim get a real screen. */
#define TERM_MAX_COLS 240
#define TERM_MAX_ROWS 90
#define VGA_MEMORY term_cells
#define VGA_WIDTH term_cols
#define VGA_HEIGHT term_rows
#define VGA_COLOR 0x0Fu

/* console.c */
extern uint16_t term_shadow[TERM_MAX_COLS * TERM_MAX_ROWS];
extern volatile uint16_t *term_cells;
extern size_t term_cols, term_rows;
extern size_t cursor_x;
extern size_t cursor_y;
extern uint8_t color;
extern int serial_console_ready;
extern uint8_t linux_console_batch;
extern uint8_t linux_wrap_pending;
extern size_t ansi_scroll_top, ansi_scroll_bottom;
extern uint8_t ansi_cursor_visible;
extern int term_defer_flush;
void clear_screen(void);
void scroll_region_down(size_t top, size_t bottom, size_t count);
void scroll_region_up(size_t top, size_t bottom, size_t count);
int console_mirror_to_serial(void);
void put_char(char c);
void update_hardware_cursor(void);
void print(const char *text);

/* ansi.c */
extern uint8_t linux_console_echo;
extern uint8_t linux_application_cursor_keys;
extern uint8_t linux_bracketed_paste; /* o programa pediu ESC[?2004h */
extern uint16_t saved_cursor_x, saved_cursor_y;
extern uint8_t sgr_fg, sgr_bg, sgr_bold, sgr_reverse;
extern uint8_t linux_alt_screen_active;
extern char console_reply[24];
extern size_t console_reply_offset, console_reply_length;
void ansi_reset_attributes(void);
void maios_linux_console_write(const char *text, size_t length);
/* Manda a saída dos programas Linux para put, em texto simples (Latin-1), sem
 * tocar na tela nem no teclado; 0 volta ao normal. */
extern void (*volatile linux_console_capture)(char c);

/* keyboard.c */
extern volatile uint8_t linux_process_active;
/* Teclas que o próximo a ler o teclado recebe primeiro. */
void maios_linux_console_unread(const uint8_t *text, size_t length);
int keyboard_unread_waiting(void);
char read_key_mode(int wait);
char read_key(void);
extern unsigned int keyboard_shortcut_mods, keyboard_shortcut_key;
int keyboard_mod_down(void);
int keyboard_shift_down(void);
/* read_key para o laço do desktop, que recebe os atalhos de copiar e colar;
 * nos outros leitores, read_key mesmo copia ou entrega o texto colado. */
enum { KEY_COPY = 0x91, KEY_PASTE = 0x92 };
char read_desktop_key(void);
void keyboard_paste_stop(void);

#endif
