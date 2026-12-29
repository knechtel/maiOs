/* Janelas lado a lado, configuração do desktop e texto do terminal que muda de
 * tamanho: a parte do desktop que não depende da tela. */
#undef NDEBUG
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include "../../src/ui/gui_tiling.c"
#include "../../src/ui/gui_config.c"

static const tile_rect_t AREA = { 8, 40, 1264, 672 };

static tile_rect_t rect_of(int window)
{
    tile_rect_t r;
    assert(tile_rect(window, AREA, 8, &r));
    return r;
}

static void assert_rect(int window, int x, int y, int w, int h)
{
    tile_rect_t r = rect_of(window);
    assert(r.x == x && r.y == y && r.w == w && r.h == h);
}

static void test_layout(void)
{
    tile_reset();
    assert(tile_insert(1, 1, 0, AREA, 8));
    assert_rect(1, 8, 40, 1264, 672);
    assert(!tile_insert(1, 1, 0, AREA, 8)); /* repetida */
    assert(tile_insert(1, 2, 1, AREA, 8));  /* larga: divide lado a lado */
    assert_rect(1, 8, 40, 628, 672);
    assert_rect(2, 644, 40, 628, 672);
    assert(tile_insert(1, 3, 2, AREA, 8));  /* alta: divide na vertical */
    assert_rect(2, 644, 40, 628, 332);
    assert_rect(3, 644, 380, 628, 332);
    assert(tile_insert(2, 4, 3, AREA, 8));  /* outra área não divide a primeira */
    assert(tile_workspace(4) == 2 && tile_workspace(3) == 1 && !tile_workspace(9));
    assert_rect(4, 8, 40, 1264, 672);

    tile_swap(1, 3);
    assert_rect(3, 8, 40, 628, 672);
    tile_swap(1, 3);
    assert(tile_toggle_split(3));
    assert_rect(2, 644, 40, 310, 672);
    assert(tile_toggle_split(3) && !tile_toggle_split(4) && !tile_toggle_split(9));

    /* Aumentar vale para os dois lados da divisão. */
    assert(tile_grow(1, 1, 100, AREA, 8));
    assert(abs(rect_of(1).w - 728) <= 2);
    assert(tile_grow(3, 1, 100, AREA, 8));
    assert(abs(rect_of(1).w - 628) <= 3);
    assert(tile_grow(3, 0, 50, AREA, 8) && abs(rect_of(3).h - 382) <= 2);
    assert(!tile_grow(1, 0, 50, AREA, 8)); /* ocupa a altura toda */
    /* Arrastar a borda de cima da de baixo: a divisão segue o mouse. */
    int top = rect_of(3).y;
    assert(tile_move_split(3, 0, 0, 30, AREA, 8) && abs(rect_of(3).y - top - 30) <= 2);
    for (int i = 0; i < 100; ++i) tile_grow(1, 1, 200, AREA, 8);
    assert(rect_of(3).w >= 100);

    tile_remove(2);
    assert(rect_of(3).h == 672);
    tile_remove(1);
    assert_rect(3, 8, 40, 1264, 672);
    tile_remove(3);
    assert(!roots[1] && roots[2]);
}

/* Operações ao acaso: as janelas cobrem a área sem se sobrepor nem vazar nós. */
static void test_random(void)
{
    tile_reset();
    srand(7);
    for (int step = 0; step < 20000; ++step) {
        int window = 1 + rand() % 20, other = 1 + rand() % 20;
        switch (rand() % 5) {
        case 0: tile_insert(1 + rand() % 3, window, other, AREA, 8); break;
        case 1: tile_remove(window); break;
        case 2: tile_swap(window, other); break;
        case 3: tile_toggle_split(window); break;
        case 4: tile_move_split(window, rand() % 2, rand() % 2, rand() % 200 - 100, AREA, 0); break;
        }
        int leaves = 0, used = 0, roots_used = 0;
        for (int i = 1; i < TILE_NODES; ++i) { used += nodes[i].used; leaves += nodes[i].used && nodes[i].window; }
        for (int i = 1; i <= TILE_WORKSPACES; ++i) roots_used += roots[i] != 0;
        assert(used == 2 * leaves - roots_used);
        for (int ws = 1; ws <= 3; ++ws) {
            long covered = 0;
            tile_rect_t r[TILE_WINDOWS];
            int count = 0;
            for (int w = 1; w <= 20; ++w) if (tile_workspace(w) == ws) {
                assert(tile_rect(w, AREA, 0, &r[count]));
                covered += (long)r[count].w * r[count].h;
                for (int i = 0; i < count; ++i)
                    assert(r[i].x >= r[count].x + r[count].w || r[count].x >= r[i].x + r[i].w ||
                           r[i].y >= r[count].y + r[count].h || r[count].y >= r[i].y + r[i].h);
                ++count;
            }
            assert(covered == (count ? (long)AREA.w * AREA.h : 0));
        }
    }
}

static void test_neighbor(void)
{
    /* Esquerda inteira; direita dividida em cima (1) e embaixo (2). */
    const tile_rect_t r[] = { { 0, 0, 600, 700 }, { 610, 0, 600, 300 }, { 610, 310, 600, 390 } };
    assert(tile_neighbor(r, 3, 0, TILE_RIGHT) == 2); /* a que divide mais borda */
    assert(tile_neighbor(r, 3, 1, TILE_LEFT) == 0 && tile_neighbor(r, 3, 2, TILE_LEFT) == 0);
    assert(tile_neighbor(r, 3, 1, TILE_DOWN) == 2 && tile_neighbor(r, 3, 2, TILE_UP) == 1);
    assert(tile_neighbor(r, 3, 0, TILE_LEFT) == -1 && tile_neighbor(r, 3, 0, TILE_UP) == -1);
}

static gui_config_t config;
static void parse(const char *text) { gui_config_parse(&config, text, strlen(text)); }

static void test_config(void)
{
    const gui_bind_t *bind;
    char keys[32];
    gui_config_parse(&config, 0, 0);
    assert(!config.error_line && config.tiling && config.dock == GUI_DOCK_AUTO);
    assert(config.mod_keys == (GUI_KEY_SUPER | GUI_KEY_ALT) && config.active_border == 0xe95420);
    assert((bind = gui_config_find(&config, 0, '\n')) && bind->action == GUI_ACTION_EXEC && !strcmp(bind->text, "terminal"));
    assert((bind = gui_config_find(&config, GUI_BIND_SHIFT, '0')) && bind->action == GUI_ACTION_TO_WORKSPACE && bind->a == 10);
    assert((bind = gui_config_find(&config, 0, '-')) && bind->a == -40 && !bind->b);
    assert((bind = gui_config_find(&config, 0, ',')) && bind->relative && bind->a == -1);
    assert(strlen(gui_config_default) < 6000); /* cabe folgado no editor */
    for (const char *p = gui_config_default; *p; ++p) assert(*p == '\n' || (*p >= 32 && *p < 127));
    int binds = config.bind_count;

    assert(gui_config_keys(&config, GUI_ACTION_EXEC, "terminal", keys, sizeof(keys)) && !strcmp(keys, "Super+Enter"));
    assert(gui_config_keys(&config, GUI_ACTION_RELOAD, 0, keys, sizeof(keys)) && !strcmp(keys, "Super+Shift+R"));

    /* O arquivo substitui os atalhos, mas as opções ausentes ficam nas iniciais. */
    parse("mod = ALT\r\n  gaps_in=0 # nada\nlayout = floating\nactive_border = 0x00FF10\n"
          "bind = $mod CTRL, F12, exec, vim /etc/a,b\nbind = MOD, x, workspace, +1\nbind = MOD, X, killactive");
    assert(!config.error_line && !config.tiling && !config.gaps_in && config.gaps_out == 8);
    assert(config.active_border == 0x00ff10 && config.bind_count == 2);
    assert((bind = gui_config_find(&config, GUI_BIND_CTRL, GUI_KEY_F1 + 11)) && !strcmp(bind->text, "vim /etc/a,b"));
    assert(gui_config_find(&config, 0, 'x')->action == GUI_ACTION_CLOSE);
    assert(gui_config_keys(&config, GUI_ACTION_EXEC, 0, keys, sizeof(keys)) && !strcmp(keys, "Alt+Ctrl+F12"));

    /* A primeira linha errada é apontada e as outras valem. */
    parse("gaps_in = 5\ngaps_in = 900\nfoo = 1\nbind = MOD, Q, killactive\n");
    assert(config.error_line == 2 && config.gaps_in == 5 && config.bind_count == 1);
    static const char *const bad[] = {
        "oi", "bind =", "bind = SHIFT, Q, killactive", "bind = MOD, QQ, killactive", "bind = MOD, Q, nada",
        "bind = MOD, Q, movefocus, x", "bind = MOD, Q, workspace, 11", "bind = MOD, Q, workspace, 0",
        "bind = MOD, Q, resizeactive, 4", "bind = MOD, Q, exec", "bind = MOD, F13, menu", "layout = x",
        "active_border = rgb(12345g)", "mod = CTRL", "mod =", "border_size = -1", "gaps_in = 99999999999999999999",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        parse(bad[i]);
        assert(config.error_line == 1 && config.error && config.bind_count == binds);
    }
    parse("");
    assert(!config.error_line && config.bind_count == binds);

    /* Lixo não pode ler fora do texto (o ASan confere). */
    srand(3);
    for (int i = 0; i < 20000; ++i) {
        static const char alphabet[] = "bind=MOD, \t#\nqx1-+()rgbexec,workspace\r\0";
        size_t length = (size_t)(rand() % 60);
        char *text = malloc(length + 1);
        for (size_t j = 0; j < length; ++j) text[j] = alphabet[(size_t)rand() % (sizeof(alphabet) - 1)];
        text = realloc(text, length ? length : 1);
        gui_config_parse(&config, text, length);
        free(text);
    }
}

enum { BLANK = 0x0F20 };
static uint16_t screen[400], next[400];
static size_t cx, cy;

static void put_screen(const char *const *lines, size_t cols, size_t rows)
{
    for (size_t i = 0; i < cols * rows; ++i) screen[i] = BLANK;
    for (size_t y = 0; y < rows && lines[y]; ++y)
        for (size_t x = 0; lines[y][x]; ++x) screen[y * cols + x] = (uint16_t)(0x0F00 | lines[y][x]);
}

static void expect_line(const uint16_t *cells, size_t cols, size_t y, const char *text)
{
    for (size_t x = 0; x < cols; ++x) {
        char want = *text ? *text++ : ' ';
        assert((char)cells[y * cols + x] == want);
    }
}

static void test_reflow(void)
{
    static const char *const lines[] = { "abcdefghij", "klm", "", "> cd", 0 };
    put_screen(lines, 10, 6);
    cx = 4; cy = 3;
    term_reflow(screen, 10, 6, next, 5, 8, BLANK, &cx, &cy);
    expect_line(next, 5, 0, "abcde"); expect_line(next, 5, 1, "fghij"); expect_line(next, 5, 2, "klm");
    expect_line(next, 5, 3, ""); expect_line(next, 5, 4, "> cd");
    assert(cx == 4 && cy == 4);
    /* De volta à largura original, o texto e o cursor voltam. */
    static uint16_t back[60];
    term_reflow(next, 5, 8, back, 10, 6, BLANK, &cx, &cy);
    assert(!memcmp(back, screen, sizeof(back)) && cx == 4 && cy == 3);
    /* Sem altura, saem as linhas de cima e o cursor continua visível. */
    term_reflow(screen, 10, 6, next, 10, 2, BLANK, &cx, &cy);
    expect_line(next, 10, 0, ""); expect_line(next, 10, 1, "> cd");
    assert(cx == 4 && cy == 1);

    srand(5);
    for (int i = 0; i < 20000; ++i) {
        size_t cols = 1 + (size_t)rand() % 20, rows = 1 + (size_t)rand() % 20;
        size_t to_cols = 1 + (size_t)rand() % 20, to_rows = 1 + (size_t)rand() % 20;
        uint16_t *from = malloc(cols * rows * 2), *to = malloc(to_cols * to_rows * 2);
        for (size_t j = 0; j < cols * rows; ++j) from[j] = rand() % 3 ? BLANK : 0x0F41;
        cx = (size_t)rand() % cols; cy = (size_t)rand() % rows;
        term_reflow(from, cols, rows, to, to_cols, to_rows, BLANK, &cx, &cy);
        assert(cx < to_cols && cy < to_rows);
        free(from); free(to);
    }
}

int main(void)
{
    test_layout();
    test_random();
    test_neighbor();
    test_config();
    test_reflow();
    return 0;
}
