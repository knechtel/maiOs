/* Área de transferência do desktop: texto UTF-8 comum ao terminal, ao editor e
 * ao navegador. Os únicos controles que guarda são '\n' e '\t'. */
#ifndef MAIOS_GUI_CLIPBOARD_H
#define MAIOS_GUI_CLIPBOARD_H

#include <stddef.h>
#include <stdint.h>

enum { CLIPBOARD_CAPACITY = 32768 };

extern char clipboard_text[CLIPBOARD_CAPACITY];
extern size_t clipboard_length;

void clipboard_clear(void);
void clipboard_set(const char *text, size_t length);
/* Células first a last (inclusive) de uma grade de terminal, em Latin-1. Os
 * espaços do fim de cada linha saem; uma linha cheia continua na seguinte. */
void clipboard_set_cells(const uint16_t *cells, size_t cols, size_t first, size_t last);
/* Próximo caractere a partir de *offset em Latin-1 ('?' se não couber), ou -1. */
int clipboard_next(size_t *offset);

/* Colagem entregue aos poucos a quem lê o teclado. Com bracketed, vai entre as
 * marcas ESC[200~ e ESC[201~, que dizem ao programa que o texto foi colado. */
void clipboard_paste_start(int bracketed);
void clipboard_paste_stop(void);
int clipboard_paste_waiting(void);
int clipboard_paste_key(void); /* em Latin-1, sem as marcas */
/* Próximo byte UTF-8; *echo recebe o caractere a ecoar, ou 0. */
int clipboard_paste_byte(char *echo);

#endif
