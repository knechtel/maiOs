/* Geometria das janelas lado a lado e do texto dos terminais redimensionados. */
#include "gui_tiling.h"

enum { TILE_NODES = 2 * TILE_WINDOWS, RATIO_ONE = 1000, RATIO_MIN = 100 };

/* Nó 0: nenhum. Folha: window != 0. Divisão: dois filhos. */
typedef struct {
    uint8_t used, parent, child[2], window, stacked;
    int ratio; /* parte do primeiro filho, em milésimos */
} tile_node_t;

static tile_node_t nodes[TILE_NODES];
static uint8_t roots[TILE_WORKSPACES + 1];

void tile_reset(void)
{
    for (int i = 0; i < TILE_NODES; ++i) nodes[i].used = 0;
    for (int i = 0; i <= TILE_WORKSPACES; ++i) roots[i] = 0;
}

static int find_leaf(int window)
{
    if (window > 0)
        for (int i = 1; i < TILE_NODES; ++i)
            if (nodes[i].used && nodes[i].window == window) return i;
    return 0;
}

static int new_node(void)
{
    for (int i = 1; i < TILE_NODES; ++i)
        if (!nodes[i].used) {
            nodes[i] = (tile_node_t){ .used = 1, .ratio = RATIO_ONE / 2 };
            return i;
        }
    return 0;
}

int tile_workspace(int window)
{
    int node = find_leaf(window);
    if (!node) return 0;
    while (nodes[node].parent) node = nodes[node].parent;
    for (int i = 1; i <= TILE_WORKSPACES; ++i) if (roots[i] == node) return i;
    return 0;
}

static tile_rect_t child_rect(int node, int second, tile_rect_t rect, int gap)
{
    int length = (nodes[node].stacked ? rect.h : rect.w) - gap;
    if (length < 0) length = 0;
    int first = length * nodes[node].ratio / RATIO_ONE;
    int offset = second ? first + gap : 0, size = second ? length - first : first;
    if (nodes[node].stacked) { rect.y += offset; rect.h = size; }
    else { rect.x += offset; rect.w = size; }
    return rect;
}

static tile_rect_t node_rect(int node, tile_rect_t area, int gap)
{
    int parent = nodes[node].parent;
    if (!parent) return area;
    return child_rect(parent, nodes[parent].child[1] == node, node_rect(parent, area, gap), gap);
}

int tile_insert(int workspace, int window, int near, tile_rect_t area, int gap)
{
    if (workspace < 1 || workspace > TILE_WORKSPACES || window < 1 || window >= TILE_WINDOWS ||
        find_leaf(window)) return 0;
    int leaf = new_node();
    if (!leaf) return 0;
    nodes[leaf].window = (uint8_t)window;
    if (!roots[workspace]) { roots[workspace] = (uint8_t)leaf; return 1; }
    int split = new_node();
    if (!split) { nodes[leaf].used = 0; return 0; }
    int target = tile_workspace(near) == workspace ? find_leaf(near) : 0;
    if (!target) {
        target = roots[workspace];
        while (!nodes[target].window) target = nodes[target].child[1];
    }
    tile_rect_t rect = node_rect(target, area, gap);
    int parent = nodes[target].parent;
    nodes[split].stacked = rect.h > rect.w;
    nodes[split].parent = (uint8_t)parent;
    nodes[split].child[0] = (uint8_t)target;
    nodes[split].child[1] = (uint8_t)leaf;
    nodes[target].parent = nodes[leaf].parent = (uint8_t)split;
    if (parent) nodes[parent].child[nodes[parent].child[1] == target] = (uint8_t)split;
    else roots[workspace] = (uint8_t)split;
    return 1;
}

void tile_remove(int window)
{
    int leaf = find_leaf(window);
    if (!leaf) return;
    int workspace = tile_workspace(window), split = nodes[leaf].parent;
    nodes[leaf].used = 0;
    if (!split) { roots[workspace] = 0; return; }
    int sibling = nodes[split].child[nodes[split].child[0] == leaf];
    int parent = nodes[split].parent;
    nodes[sibling].parent = (uint8_t)parent;
    if (parent) nodes[parent].child[nodes[parent].child[1] == split] = (uint8_t)sibling;
    else roots[workspace] = (uint8_t)sibling;
    nodes[split].used = 0;
}

int tile_rect(int window, tile_rect_t area, int gap, tile_rect_t *rect)
{
    int leaf = find_leaf(window);
    if (!leaf) return 0;
    *rect = node_rect(leaf, area, gap);
    return 1;
}

void tile_swap(int a, int b)
{
    int first = find_leaf(a), second = find_leaf(b);
    if (!first || !second) return;
    nodes[first].window = (uint8_t)b;
    nodes[second].window = (uint8_t)a;
}

int tile_toggle_split(int window)
{
    int split = nodes[find_leaf(window)].parent;
    if (!find_leaf(window) || !split) return 0;
    nodes[split].stacked ^= 1;
    return 1;
}

/* Divisão mais próxima da janela na direção, com ela no filho pedido. */
static int find_split(int leaf, int horizontal, int child)
{
    for (int node = leaf; nodes[node].parent; node = nodes[node].parent) {
        int split = nodes[node].parent;
        if (nodes[split].stacked != horizontal && nodes[split].child[child] == node) return split;
    }
    return 0;
}

static void move_split(int split, int delta, tile_rect_t area, int gap)
{
    tile_rect_t rect = node_rect(split, area, gap);
    int length = (nodes[split].stacked ? rect.h : rect.w) - gap;
    if (length <= 0) return;
    int first = length * nodes[split].ratio / RATIO_ONE + delta;
    /* Arredonda para cima: child_rect trunca, e movimentos de um ponto se perderiam. */
    int ratio = first <= 0 ? 0 : (first * RATIO_ONE + length - 1) / length;
    if (ratio < RATIO_MIN) ratio = RATIO_MIN;
    if (ratio > RATIO_ONE - RATIO_MIN) ratio = RATIO_ONE - RATIO_MIN;
    nodes[split].ratio = ratio;
}

int tile_move_split(int window, int horizontal, int side, int delta, tile_rect_t area, int gap)
{
    int leaf = find_leaf(window);
    if (!leaf) return 0;
    horizontal = !!horizontal;
    /* A borda direita da janela é uma divisão em que ela está no primeiro filho. */
    int split = find_split(leaf, horizontal, !side);
    if (!split) split = find_split(leaf, horizontal, !!side);
    if (!split) return 0;
    move_split(split, delta, area, gap);
    return 1;
}

int tile_grow(int window, int horizontal, int delta, tile_rect_t area, int gap)
{
    int leaf = find_leaf(window);
    if (!leaf) return 0;
    horizontal = !!horizontal;
    int split = find_split(leaf, horizontal, 0);
    if (!split) { split = find_split(leaf, horizontal, 1); delta = -delta; }
    if (!split) return 0;
    move_split(split, delta, area, gap);
    return 1;
}

int tile_neighbor(const tile_rect_t *rects, int count, int from, int direction)
{
    if (from < 0 || from >= count) return -1;
    int vertical = direction == TILE_UP || direction == TILE_DOWN;
    int forward = direction == TILE_RIGHT || direction == TILE_DOWN;
    tile_rect_t f = rects[from];
    int f_start = vertical ? f.y : f.x, f_size = vertical ? f.h : f.w;
    int f_side = vertical ? f.x : f.y, f_width = vertical ? f.w : f.h;
    int best = -1, best_distance = 0, best_overlap = 0;
    for (int i = 0; i < count; ++i) {
        if (i == from) continue;
        tile_rect_t r = rects[i];
        int start = vertical ? r.y : r.x, size = vertical ? r.h : r.w;
        int side = vertical ? r.x : r.y, width = vertical ? r.w : r.h;
        int center = 2 * start + size - (2 * f_start + f_size);
        if (forward ? center <= 0 : center >= 0) continue;
        int low = side > f_side ? side : f_side;
        int high = side + width < f_side + f_width ? side + width : f_side + f_width;
        int overlap = high - low;
        if (overlap <= 0) continue;
        int distance = forward ? start - (f_start + f_size) : f_start - (start + size);
        if (distance < 0) distance = 0;
        if (best < 0 || distance < best_distance ||
            (distance == best_distance && overlap > best_overlap)) {
            best = i; best_distance = distance; best_overlap = overlap;
        }
    }
    return best;
}

static size_t row_length(const uint16_t *row, size_t cols)
{
    while (cols && (row[cols - 1] & 0xFFu) == ' ' && !(row[cols - 1] >> 12)) --cols;
    return cols;
}

void term_reflow(const uint16_t *old, size_t old_cols, size_t old_rows, uint16_t *out,
                 size_t cols, size_t rows, uint16_t blank, size_t *cursor_x, size_t *cursor_y)
{
    size_t last = *cursor_y < old_rows ? *cursor_y : old_rows - 1;
    for (size_t r = last + 1; r < old_rows; ++r) if (row_length(old + r * old_cols, old_cols)) last = r;
    size_t skip = 0, new_x = 0, new_y = 0;
    for (size_t i = 0; i < cols * rows; ++i) out[i] = blank;
    /* A primeira passada mede (total de linhas e posição do cursor); a segunda copia. */
    for (int copy = 0; copy < 2; ++copy) {
        size_t y = 0, x = 0;
        for (size_t r = 0; r <= last; ++r) {
            const uint16_t *row = old + r * old_cols;
            size_t length = row_length(row, old_cols), cursor_row = 0;
            if (r == *cursor_y) {
                cursor_row = y + (x + *cursor_x) / cols;
                if (!copy) { new_y = cursor_row; new_x = (x + *cursor_x) % cols; }
            }
            for (size_t i = 0; i < length; ++i) {
                if (x == cols) { x = 0; ++y; }
                if (copy && y >= skip && y - skip < rows) out[(y - skip) * cols + x] = row[i];
                ++x;
            }
            if (cursor_row > y) { y = cursor_row; x = 0; }
            if (length < old_cols || r == last) { ++y; x = 0; }
        }
        if (!copy) {
            skip = y > rows ? y - rows : 0;
            if (skip > new_y) skip = new_y;
        }
    }
    *cursor_x = new_x;
    *cursor_y = new_y - skip;
}
