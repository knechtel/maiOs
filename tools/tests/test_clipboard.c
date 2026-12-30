/* Área de transferência, seleção e edição no editor e no navegador, com a tela
 * e o disco substituídos. */
#include <stdlib.h>
#include <string.h>
#include "kernel_stubs.h"
#include "../../src/ui/gui_clipboard.c"
#include "../../src/ui/gui_files.c"
#include "../../src/ui/gui_browser.c"

/* Janela de 45 + 9 * 10 de largura: 10 colunas no editor. */
static int window_w = 36 + 9 * 10, window_h = 96 + 18 * 4, shift;
int gui_mouse_buttons, gui_config_changed;
gui_config_t gui_config;
int disk_ready;
int network_stack_ready;
void gui_window_bounds(int window, int *x, int *y, int *w, int *h) { (void)window; *x = *y = 0; *w = window_w; *h = window_h; }
void gui_content_bounds(int window, int *x, int *y, int *w, int *h) { gui_window_bounds(window, x, y, w, h); }
int keyboard_shift_down(void) { return shift; }
int streq(const char *a, const char *b) { return !strcmp(a, b); }
int starts_with(const char *text, const char *prefix) { return !strncmp(text, prefix, strlen(prefix)); }

/* Nada disto é alcançado pelos testes; o nome vai pelo asm para não repetir os
 * protótipos. */
#define UNUSED(name) void unused_##name(void) __asm__(#name); void unused_##name(void) { abort(); }
UNUSED(ext4_pwd) UNUSED(ext4_chdir) UNUSED(ext4_list) UNUSED(ext4_entry_type) UNUSED(ext4_read_start)
UNUSED(ext4_read_block) UNUSED(ext4_read_end) UNUSED(ext4_write)
UNUSED(theme_fill) UNUSED(theme_outline) UNUSED(theme_text) UNUSED(theme_icon) UNUSED(theme_mono_char)
UNUSED(gui_char) UNUSED(gui_text)
UNUSED(net_tcp_server_busy) UNUSED(net_clear_interrupt) UNUSED(net_dns_resolve) UNUSED(net_tcp_connect)
UNUSED(net_tcp_send) UNUSED(net_tcp_receive) UNUSED(net_tcp_last_read_error) UNUSED(net_tcp_close)
UNUSED(parse_ipv4) UNUSED(parse_port)

static void copied(const char *want)
{
    assert(clipboard_length == strlen(want) && !memcmp(clipboard_text, want, clipboard_length));
}

static void set(const char *text) { clipboard_set(text, strlen(text)); }

static void test_text(void)
{
    set("a\tb\r\nc\033[1m\x7f"); copied("a\tb\nc[1m");
    set("\xc3\xa7\xe2\x82\xac\xf0\x9f\x98\x80\xc2\x85"); copied("\xc3\xa7\xe2\x82\xac\xf0\x9f\x98\x80");
    set("x\xc3"); copied("x?");              /* cortado no meio */
    set("\xff\x80y\xc0\xaf"); copied("??y??"); /* inválidos */
    set("a\xc3\xa7\xe2\x82\xac");
    size_t offset = 0;
    assert(clipboard_next(&offset) == 'a' && clipboard_next(&offset) == 0xE7);
    assert(clipboard_next(&offset) == '?' && clipboard_next(&offset) == -1);

    static char big[CLIPBOARD_CAPACITY + 1];
    memset(big, 'a', sizeof(big));
    memcpy(big + CLIPBOARD_CAPACITY - 1, "\xc3\xa7", 2);
    clipboard_set(big, sizeof(big));
    assert(clipboard_length == CLIPBOARD_CAPACITY - 1); /* não corta o caractere */
}

static void test_cells(void)
{
    uint16_t cells[24];
    for (int i = 0; i < 24; ++i) cells[i] = i < 20 ? 0x0F20 : 0x0F00;
    const char *rows[] = { "ab", "\xe7" "bcdefgh", "ij" }; /* a segunda linha continua na terceira */
    for (int y = 0; y < 3; ++y) for (int x = 0; rows[y][x]; ++x) cells[y * 8 + x] = (uint16_t)(0x0F00 | (uint8_t)rows[y][x]);
    clipboard_set_cells(cells, 8, 0, 23); copied("ab\n\xc3\xa7" "bcdefghij");
    clipboard_set_cells(cells, 8, 1, 9); copied("b\n\xc3\xa7" "b");
    clipboard_set_cells(cells, 8, 10, 12); copied("cde");
    clipboard_set_cells(cells, 8, 4, 6); copied("");
}

static void pasted(int bracketed, const char *want)
{
    clipboard_paste_start(bracketed);
    char echo;
    for (; *want; ++want) assert(clipboard_paste_waiting() && clipboard_paste_byte(&echo) == (uint8_t)*want);
    assert(!clipboard_paste_waiting() && clipboard_paste_byte(&echo) == -1);
}

static void test_paste(void)
{
    set("a\n\xc3\xa7");
    pasted(0, "a\n\xc3\xa7");
    pasted(1, "\033[200~a\n\xc3\xa7\033[201~");
    pasted(1, "\033[200~a\n\xc3\xa7\033[201~");
    clipboard_paste_start(0);
    assert(clipboard_paste_key() == 'a' && clipboard_paste_key() == '\n' && clipboard_paste_key() == 0xE7);
    assert(!clipboard_paste_waiting() && clipboard_paste_key() == -1);
    char echo;
    clipboard_paste_start(0);
    clipboard_paste_byte(&echo); assert(echo == 'a');
    clipboard_paste_byte(&echo); clipboard_paste_byte(&echo); assert((uint8_t)echo == 0xE7);
    clipboard_paste_byte(&echo); assert(!echo);
    clipboard_paste_start(1);
    set("outro"); /* copiar no meio cancela a colagem */
    assert(!clipboard_paste_waiting());
    clipboard_clear(); clipboard_paste_start(1);
    assert(!clipboard_paste_waiting());
}

static void editor(const char *text)
{
    gui_editor_new = 0; gui_editor_cursor = gui_editor_scroll = 0; gui_editor_anchor = EDITOR_NO_ANCHOR;
    gui_editor_fill(text);
    gui_editor_dirty = 0;
}

static void edited(const char *want, size_t cursor)
{
    assert(gui_editor_length == strlen(want) && !memcmp(gui_editor_text, want, gui_editor_length));
    assert(gui_editor_cursor == cursor);
}

enum { UP = 0x80, DOWN, LEFT, RIGHT, DELETE = 0x86, SELECT_ALL = 1, COPY = 3, PASTE = 22, CUT = 24 };
static void key(int code, int times) { while (times--) gui_editor_key((char)code); }
static void shifted(int code, int times) { shift = 1; key(code, times); shift = 0; }

static void test_editor(void)
{
    editor("ola mundo\nfim");
    key(COPY, 1); assert(!gui_editor_dirty);
    shifted(RIGHT, 3); key(COPY, 1); copied("ola");
    assert(!gui_editor_dirty);
    key(RIGHT, 1); assert(gui_editor_cursor == 3); /* vai para o fim da seleção */
    key(PASTE, 1); edited("olaola mundo\nfim", 6); assert(gui_editor_dirty);
    shifted(LEFT, 3); key('x', 1); edited("olax mundo\nfim", 4);
    shifted(LEFT, 1); key('\b', 1); edited("ola mundo\nfim", 3);
    key('\b', 1); edited("ol mundo\nfim", 2);
    key(DELETE, 1); edited("olmundo\nfim", 2);
    shifted(DOWN, 1); key(CUT, 1); edited("olm", 2); copied("mundo\nfi");
    key(SELECT_ALL, 1); key(PASTE, 1); edited("mundo\nfi", 8);
    key(UP, 1); assert(gui_editor_cursor == 2);
    key(UP, 1); assert(gui_editor_cursor == 2);
    key(DOWN, 2); assert(gui_editor_cursor == 8);

    /* O que não cabe não entra pela metade. */
    static char big[GUI_EDITOR_CAPACITY + 1];
    memset(big, 'a', GUI_EDITOR_CAPACITY - 1);
    editor(big);
    set("bc"); key(PASTE, 1);
    assert(gui_editor_length == GUI_EDITOR_CAPACITY - 1 && !gui_editor_dirty);
    key(SELECT_ALL, 1); key(PASTE, 1); edited("bc", 2);

    /* Mouse: dez colunas de 9x18 a partir de (18, 66). */
    editor("0123456789abc\nlinha\n\nfim\nx\ny");
    gui_mouse_buttons = 1;
    assert(gui_editor_select_start(18 + 9 * 2, 66 + 5));
    assert(gui_editor_select_update(18 + 9 * 2, 66 + 18 + 5)); /* continuação da primeira linha */
    key(COPY, 1); copied("23456789ab");
    assert(gui_editor_select_update(5000, 66 + 18 * 2)); key(COPY, 1); copied("23456789abc\nlinha");
    gui_editor_scroll = 0;
    assert(gui_editor_select_update(18, 5000)); /* abaixo da janela: uma linha além */
    assert(gui_editor_cursor == 21);
    assert(gui_editor_select_update(0, 0) && gui_editor_cursor == 0); key(COPY, 1); copied("01");
    gui_mouse_buttons = 0;
    assert(!gui_editor_select_update(18, 100) && !gui_editor_selecting);
    assert(!gui_editor_select_start(20, 40)); /* fora do texto */

    gui_editor_new = 1; gui_editor_name[0] = 0;
    set("/etc/no\xc3\xa7me\nresto"); key(PASTE, 1);
    assert(!strcmp(gui_editor_name, "etcnome"));

    srand(11);
    editor("");
    for (int i = 0; i < 200000; ++i) {
        static const int codes[] = { UP, DOWN, LEFT, RIGHT, LEFT, RIGHT, DELETE, '\b', 'a', '\n', 'b', COPY, CUT, PASTE, SELECT_ALL };
        int code = codes[rand() % (rand() % 50 ? 14 : 15)];
        shift = rand() % 2;
        if (rand() % 10) key(code, 1);
        else {
            gui_mouse_buttons = 1;
            gui_editor_select_start(rand() % 200, rand() % 200);
            gui_editor_select_update(rand() % 200 - 50, rand() % 300 - 50);
        }
        assert(gui_editor_length <= GUI_EDITOR_CAPACITY && gui_editor_cursor <= gui_editor_length);
        assert(gui_editor_anchor == EDITOR_NO_ANCHOR || gui_editor_anchor <= gui_editor_length);
    }
    shift = 0;
}

static void browser_keys(int code) { gui_browser_key((char)code); }

static void test_browser(void)
{
    window_w = 20 + 6 * 10; window_h = 110 + 10 * 3;
    set(" http://10.0.2.2/a b\nresto");
    browser_keys(PASTE); assert(!strcmp(gui_browser_url, "http://10.0.2.2/ab"));
    browser_keys('c'); assert(!strcmp(gui_browser_url, "http://10.0.2.2/abc"));
    browser_keys(12); browser_keys(COPY); copied("http://10.0.2.2/abc");
    set("novo"); browser_keys(PASTE); assert(!strcmp(gui_browser_url, "novo")); /* no lugar do antigo */
    browser_keys(PASTE); assert(!strcmp(gui_browser_url, "novonovo"));
    browser_keys(SELECT_ALL); browser_keys(CUT); assert(!gui_browser_length); copied("novonovo");
    for (int i = 0; i < 100; ++i) browser_keys(PASTE);
    assert(gui_browser_length == sizeof(gui_browser_url) - 1 && !gui_browser_url[gui_browser_length]);

    strcpy(gui_browser_text, "0123456789abc\nlinha\n\nfim\nx\ny");
    gui_mouse_buttons = 1;
    assert(gui_browser_select_start(10 + 6 * 2, 86));
    assert(gui_browser_select_update(10 + 6 * 2, 96)); browser_keys(COPY); copied("23456789ab");
    assert(gui_browser_select_update(5000, 106)); browser_keys(COPY); copied("23456789abc\nlinha");
    for (int i = 0; i < 10; ++i) gui_browser_select_update(5000, 5000);
    browser_keys(COPY); copied("23456789abc\nlinha\n\nfim\nx\ny");
    assert(gui_browser_scroll == 4); /* sete linhas, três visíveis */
    for (int i = 0; i < 10; ++i) gui_browser_select_update(0, 0);
    assert(!gui_browser_scroll); browser_keys(COPY); copied("01");
    gui_mouse_buttons = 0;
    assert(!gui_browser_select_update(50, 100));
    browser_keys(SELECT_ALL); browser_keys(COPY); assert(clipboard_length == strlen(gui_browser_text));
}

int main(void)
{
    test_text();
    test_cells();
    test_paste();
    test_editor();
    test_browser();
    return 0;
}
