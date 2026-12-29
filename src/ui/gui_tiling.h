/* Janelas lado a lado: uma árvore de divisões por área de trabalho, como o
 * layout "dwindle" do Hyprland. Só geometria: não desenha nem conhece janelas
 * além do número delas. */
#ifndef MAIOS_GUI_TILING_H
#define MAIOS_GUI_TILING_H

#include <stddef.h>
#include <stdint.h>

enum { TILE_WINDOWS = 32, TILE_WORKSPACES = 10 };
enum { TILE_LEFT, TILE_RIGHT, TILE_UP, TILE_DOWN };

typedef struct { int x, y, w, h; } tile_rect_t;

void tile_reset(void);
/* Área de trabalho (1 a TILE_WORKSPACES) em que a janela está, ou 0. */
int tile_workspace(int window);
/* Divide ao meio o espaço de near (0 ou ausente: o da última janela), no lado
 * mais comprido, e põe a janela nova na segunda metade. */
int tile_insert(int workspace, int window, int near, tile_rect_t area, int gap);
/* A vizinha ocupa o espaço que sobrou. */
void tile_remove(int window);
int tile_rect(int window, tile_rect_t area, int gap, tile_rect_t *rect);
void tile_swap(int a, int b);
/* Troca a divisão que contém a janela entre lado a lado e uma sobre a outra. */
int tile_toggle_split(int window);
/* Move em delta a divisão mais próxima na direção pedida. side escolhe a borda
 * da janela: 0 a da esquerda/cima, 1 a da direita/baixo; sem divisão nesse
 * lado, usa a do outro. Devolve 0 se não há o que mover. */
int tile_move_split(int window, int horizontal, int side, int delta, tile_rect_t area, int gap);
/* Como tile_move_split, mas delta positivo sempre aumenta a janela. */
int tile_grow(int window, int horizontal, int delta, tile_rect_t area, int gap);
/* Índice do retângulo vizinho de rects[from] na direção, ou -1. */
int tile_neighbor(const tile_rect_t *rects, int count, int from, int direction);

/* Reencaixa o texto de um terminal de old_cols x old_rows células em out, de
 * cols x rows: linhas quebradas pela borda se juntam ou se dividem, e as mais
 * antigas saem por cima se não couberem. O cursor acompanha o texto. */
void term_reflow(const uint16_t *old, size_t old_cols, size_t old_rows, uint16_t *out,
                 size_t cols, size_t rows, uint16_t blank, size_t *cursor_x, size_t *cursor_y);

#endif
