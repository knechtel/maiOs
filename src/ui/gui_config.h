/* Configuração do desktop (/etc/maios/desktop.conf), no estilo do Hyprland. */
#ifndef MAIOS_GUI_CONFIG_H
#define MAIOS_GUI_CONFIG_H

#include <stddef.h>
#include <stdint.h>

#define GUI_CONFIG_DIRECTORY "/etc/maios"
#define GUI_CONFIG_NAME "desktop.conf"

/* Teclas que valem como MOD, e o que mais estava apertado num atalho. */
enum { GUI_KEY_SUPER = 1, GUI_KEY_ALT = 2 };
enum { GUI_BIND_SHIFT = 1, GUI_BIND_CTRL = 2 };

/* Tecla de um atalho: o caractere sem Shift ou um destes. */
enum {
    GUI_KEY_UP = 0x80, GUI_KEY_DOWN, GUI_KEY_LEFT, GUI_KEY_RIGHT, GUI_KEY_HOME, GUI_KEY_END,
    GUI_KEY_DELETE, GUI_KEY_PAGE_UP = 0x88, GUI_KEY_PAGE_DOWN, GUI_KEY_INSERT,
    GUI_KEY_F1 = 0xE8 /* a F12 = 0xF3 */
};

enum gui_action {
    GUI_ACTION_NONE, GUI_ACTION_EXEC, GUI_ACTION_CLOSE, GUI_ACTION_FLOAT, GUI_ACTION_FULLSCREEN,
    GUI_ACTION_SPLIT, GUI_ACTION_MINIMIZE, GUI_ACTION_FOCUS, GUI_ACTION_MOVE, GUI_ACTION_RESIZE,
    GUI_ACTION_CYCLE, GUI_ACTION_WORKSPACE, GUI_ACTION_TO_WORKSPACE, GUI_ACTION_TO_WORKSPACE_SILENT,
    GUI_ACTION_MENU, GUI_ACTION_CONFIG, GUI_ACTION_RELOAD, GUI_ACTION_EXIT
};

enum { GUI_DOCK_OFF, GUI_DOCK_ON, GUI_DOCK_AUTO };
enum { GUI_CONFIG_BINDS = 96, GUI_CONFIG_TEXT = 64, GUI_CONFIG_MAX = 8192 };

typedef struct {
    uint8_t mods, key, action;
    uint8_t relative;             /* workspace: a é um deslocamento */
    int16_t a, b;                 /* direção, área de trabalho ou dx, dy */
    char text[GUI_CONFIG_TEXT];   /* exec */
} gui_bind_t;

typedef struct {
    int tiling, gaps_in, gaps_out, border_size, rounding, titlebar, follow_mouse, dock;
    int mod_keys;
    uint32_t active_border, inactive_border;
    int bind_count;
    gui_bind_t binds[GUI_CONFIG_BINDS];
    int error_line;      /* primeira linha recusada, ou 0 */
    const char *error;
} gui_config_t;

/* Configuração inicial, também usada como modelo do arquivo. */
extern const char gui_config_default[];

/* Lê o texto sobre os valores iniciais. Linhas inválidas são puladas e a
 * primeira fica em error. Sem nenhum bind válido, valem os atalhos iniciais. */
void gui_config_parse(gui_config_t *config, const char *text, size_t length);
const gui_bind_t *gui_config_find(const gui_config_t *config, unsigned int mods, unsigned int key);
/* Escreve em out as teclas ("Super+Shift+Q") do primeiro atalho com a ação (e,
 * para exec, com o texto). Devolve 0 se não há nenhum. */
int gui_config_keys(const gui_config_t *config, int action, const char *text, char *out, size_t capacity);

#endif
