/* Terminais de texto e teclado. */
#ifndef MAIOS_CONSOLE_H
#define MAIOS_CONSOLE_H

#include <stddef.h>
#include <stdint.h>
#include "linux_console.h"

/* Character grid of a terminal. Without a framebuffer the text mode one is the
 * VGA text buffer (80x25); on the desktop each terminal has a RAM grid sized to
 * its window, so full-screen programs such as Vim get a real screen. */
#define TERM_MAX_COLS 240
#define TERM_MAX_ROWS 90
#define TERM_COMMAND_MAX 1100 /* INPUT_SIZE */
#define VGA_MEMORY console->cells
#define VGA_WIDTH console->cols
#define VGA_HEIGHT console->rows
#define VGA_COLOR 0x0Fu

typedef struct {
    size_t x, y, top, bottom;
    uint8_t cursor_visible;
    uint16_t cells[TERM_MAX_COLS * TERM_MAX_ROWS];
} console_screen_t;

typedef struct {
    volatile uint16_t *cells; /* shadow, ou a memória de texto VGA */
    size_t cols, rows, x, y;
    size_t scroll_top, scroll_bottom;
    uint16_t saved_x, saved_y;
    uint8_t color, sgr_fg, sgr_bg, sgr_bold, sgr_reverse;
    uint8_t cursor_visible;
    /* VT100 "pending wrap": a Linux program that writes the last column leaves
     * the cursor there; the line only breaks when the next printable character
     * comes. ncurses (terminfo xenl) counts on it and positions relative to that
     * column. */
    uint8_t wrap_pending;
    uint8_t application_cursor_keys;
    uint8_t bracketed_paste;           /* o programa pediu ESC[?2004h */
    uint8_t alt_screen;                /* a tela normal espera em primary */
    /* ansi.c: sequência pela metade. */
    uint8_t ansi_state, ansi_private, ansi_param_index, ansi_string_escape, utf8_need;
    uint16_t ansi_params[4];
    uint32_t utf8_value;
    volatile uint8_t dirty;            /* mudou e a janela ainda não foi redesenhada */

    /* Programa Linux em primeiro plano, e o que dizer quando ele acabar. */
    uint32_t program;                  /* pid; 0: o shell do maiOS */
    uint8_t quiet, full_screen;
    void (*finished)(int status);      /* 0: a mensagem comum */

    /* Janela do desktop (gui_terminal.c). */
    uint8_t open, started;
    size_t command_length;
    char command[TERM_COMMAND_MAX];
    char cwd[512];

    uint16_t shadow[TERM_MAX_COLS * TERM_MAX_ROWS];
    console_screen_t primary;
} console_t;

/* consoles[0] é o do modo texto; a janela de terminal i usa consoles[i + 1]. */
extern console_t consoles[LINUX_CONSOLES];
/* Onde print() escreve: o terminal em uso pelo shell do maiOS. */
extern console_t *console;

/* console.c */
extern int serial_console_ready;
extern uint8_t linux_console_batch;
extern int term_defer_flush;
void console_init(void);
/* Programas Linux escrevem nos terminais de outras CPUs: quem mexe num terminal
 * fica entre estas duas. Valem a partir de console_shared, com o escalonador. */
extern uint8_t console_shared;
void console_enter(void);
void console_leave(void);
/* Troca o terminal de print() e devolve o anterior. */
console_t *console_select(console_t *target);
void clear_screen(void);
void scroll_region_down(size_t top, size_t bottom, size_t count);
void scroll_region_up(size_t top, size_t bottom, size_t count);
int console_mirror_to_serial(void);
void put_char(char c);
void update_hardware_cursor(void);
void print(const char *text);

/* ansi.c */
void ansi_reset_attributes(void);
/* Volta ao modo normal o que um programa deixou mudado (cores, tela alternativa). */
void console_reset(void);
void maios_linux_console_write(const char *text, size_t length);

/* keyboard.c */
/* Teclas que o próximo a ler o teclado recebe primeiro. */
void maios_linux_console_unread(const uint8_t *text, size_t length);
int keyboard_unread_waiting(void);
/* Entrega uma tecla de read_key() ao programa do terminal. */
void console_program_key(const console_t *target, uint8_t key);
/* Espera o programa do terminal em uso acabar, com o teclado entregue a ele, e
 * devolve o código de saída. */
int console_program_wait(uint32_t pid);
/* O que o programa não leu volta para o shell. */
void console_program_unread(const console_t *target);
/* Cola no programa do terminal, aos poucos (console_paste_pump). */
void console_paste_start(const console_t *target);
void console_paste_stop(const console_t *target);
void console_paste_pump(void);
char read_key_mode(int wait);
char read_key(void);
extern unsigned int keyboard_shortcut_mods, keyboard_shortcut_key;
int keyboard_mod_down(void);
int keyboard_shift_down(void);
/* read_key para o laço do desktop, que recebe os atalhos de copiar e colar;
 * nos outros leitores, read_key mesmo copia ou entrega o texto colado. */
enum { KEY_COPY = 0x91, KEY_PASTE = 0x92 };
char read_desktop_key(void);

#endif
