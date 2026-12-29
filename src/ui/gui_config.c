/* Leitura de /etc/maios/desktop.conf: opções e atalhos do desktop. */
#include "gui_config.h"
#include "gui_tiling.h"

/* Só ASCII: o editor do desktop não mostra acentos. */
const char gui_config_default[] =
"# Area de trabalho do maiOS. Sintaxe parecida com a do Hyprland.\n"
"# Salvar no editor do desktop (Ctrl+S) ja aplica; MOD+Shift+R recarrega.\n"
"# Apague este arquivo para voltar aos valores iniciais.\n"
"\n"
"# Teclas que valem como MOD: SUPER, ALT ou as duas.\n"
"mod = SUPER ALT\n"
"\n"
"# dwindle: janelas lado a lado; floating: janelas soltas.\n"
"layout = dwindle\n"
"gaps_in = 4\n"
"gaps_out = 8\n"
"border_size = 2\n"
"rounding = 10\n"
"active_border = rgb(e95420)\n"
"inactive_border = rgb(4a4552)\n"
"# Barra de titulo nas janelas lado a lado: 0 ou 1.\n"
"titlebar = 0\n"
"# O foco segue o mouse: 0 ou 1.\n"
"follow_mouse = 1\n"
"# auto: some quando ha janelas lado a lado; on; off.\n"
"dock = auto\n"
"\n"
"# bind = MOD [SHIFT] [CTRL], TECLA, ACAO[, ARGUMENTO]\n"
"# exec: terminal, arquivos, navegador, netsurf, firefox, sobre, ou um\n"
"# comando do maiOS, que abre num terminal novo.\n"
"bind = MOD, RETURN, exec, terminal\n"
"bind = MOD, E, exec, arquivos\n"
"bind = MOD, B, exec, firefox\n"
"bind = MOD, SPACE, menu\n"
"bind = MOD, C, config\n"
"bind = MOD SHIFT, R, reload\n"
"bind = MOD SHIFT, M, exit\n"
"\n"
"bind = MOD, Q, killactive\n"
"bind = MOD, W, killactive\n"
"bind = MOD, V, togglefloating\n"
"bind = MOD, T, togglefloating\n"
"bind = MOD, F, fullscreen\n"
"bind = MOD, J, togglesplit\n"
"bind = MOD, N, minimize\n"
"bind = MOD, TAB, cyclenext\n"
"\n"
"bind = MOD, LEFT, movefocus, l\n"
"bind = MOD, RIGHT, movefocus, r\n"
"bind = MOD, UP, movefocus, u\n"
"bind = MOD, DOWN, movefocus, d\n"
"bind = MOD SHIFT, LEFT, movewindow, l\n"
"bind = MOD SHIFT, RIGHT, movewindow, r\n"
"bind = MOD SHIFT, UP, movewindow, u\n"
"bind = MOD SHIFT, DOWN, movewindow, d\n"
"bind = MOD, MINUS, resizeactive, -40 0\n"
"bind = MOD, EQUAL, resizeactive, 40 0\n"
"bind = MOD SHIFT, MINUS, resizeactive, 0 -40\n"
"bind = MOD SHIFT, EQUAL, resizeactive, 0 40\n"
"\n"
"bind = MOD, 1, workspace, 1\n"
"bind = MOD, 2, workspace, 2\n"
"bind = MOD, 3, workspace, 3\n"
"bind = MOD, 4, workspace, 4\n"
"bind = MOD, 5, workspace, 5\n"
"bind = MOD, 6, workspace, 6\n"
"bind = MOD, 7, workspace, 7\n"
"bind = MOD, 8, workspace, 8\n"
"bind = MOD, 9, workspace, 9\n"
"bind = MOD, 0, workspace, 10\n"
"bind = MOD, COMMA, workspace, -1\n"
"bind = MOD, PERIOD, workspace, +1\n"
"bind = MOD SHIFT, 1, movetoworkspace, 1\n"
"bind = MOD SHIFT, 2, movetoworkspace, 2\n"
"bind = MOD SHIFT, 3, movetoworkspace, 3\n"
"bind = MOD SHIFT, 4, movetoworkspace, 4\n"
"bind = MOD SHIFT, 5, movetoworkspace, 5\n"
"bind = MOD SHIFT, 6, movetoworkspace, 6\n"
"bind = MOD SHIFT, 7, movetoworkspace, 7\n"
"bind = MOD SHIFT, 8, movetoworkspace, 8\n"
"bind = MOD SHIFT, 9, movetoworkspace, 9\n"
"bind = MOD SHIFT, 0, movetoworkspace, 10\n";

/* Trecho do texto, sem espaços nas pontas. */
typedef struct { const char *start; size_t length; } span_t;

static int is_space(char c) { return c == ' ' || c == '\t' || c == '\r'; }

static span_t trim(const char *start, const char *end)
{
    while (start < end && is_space(*start)) ++start;
    while (end > start && is_space(end[-1])) --end;
    return (span_t){ start, (size_t)(end - start) };
}

/* Corta em separator: devolve o que vem antes e deixa em rest o que vem depois. */
static span_t cut(span_t *rest, char separator)
{
    const char *end = rest->start + rest->length, *p = rest->start;
    while (p < end && *p != separator) ++p;
    span_t part = trim(rest->start, p);
    *rest = p < end ? trim(p + 1, end) : (span_t){ end, 0 };
    return part;
}

static char lower(char c) { return c >= 'A' && c <= 'Z' ? (char)(c + 32) : c; }

static int is(span_t s, const char *text)
{
    size_t i = 0;
    while (i < s.length && text[i] && lower(s.start[i]) == lower(text[i])) ++i;
    return i == s.length && !text[i];
}

static int number(span_t s, int low, int high, int *value)
{
    size_t i = 0;
    int negative = 0, n = 0;
    if (s.length && (s.start[0] == '-' || s.start[0] == '+')) { negative = s.start[0] == '-'; ++i; }
    if (i == s.length) return 0;
    for (; i < s.length; ++i) {
        if (s.start[i] < '0' || s.start[i] > '9' || n > 100000) return 0;
        n = n * 10 + (s.start[i] - '0');
    }
    if (negative) n = -n;
    if (n < low || n > high) return 0;
    *value = n;
    return 1;
}

/* rgb(rrggbb), 0xrrggbb ou rrggbb. */
static int parse_color(span_t s, uint32_t *value)
{
    if (s.length == 11 && is((span_t){ s.start, 4 }, "rgb(") && s.start[10] == ')')
        s = (span_t){ s.start + 4, 6 };
    else if (s.length == 8 && is((span_t){ s.start, 2 }, "0x")) s = (span_t){ s.start + 2, 6 };
    if (s.length != 6) return 0;
    uint32_t color = 0;
    for (size_t i = 0; i < 6; ++i) {
        char c = lower(s.start[i]);
        if (c >= '0' && c <= '9') color = color << 4 | (uint32_t)(c - '0');
        else if (c >= 'a' && c <= 'f') color = color << 4 | (uint32_t)(c - 'a' + 10);
        else return 0;
    }
    *value = color;
    return 1;
}

static const struct { const char *name, *label; uint8_t key; } key_names[] = {
    { "RETURN", "Enter", '\n' }, { "ENTER", "Enter", '\n' }, { "SPACE", "Espa\347o", ' ' },
    { "TAB", "Tab", '\t' }, { "ESCAPE", "Esc", 0x1b }, { "BACKSPACE", "Backspace", '\b' },
    { "MINUS", "-", '-' }, { "EQUAL", "=", '=' }, { "COMMA", ",", ',' }, { "PERIOD", ".", '.' },
    { "LEFT", "Esquerda", GUI_KEY_LEFT }, { "RIGHT", "Direita", GUI_KEY_RIGHT },
    { "UP", "Cima", GUI_KEY_UP }, { "DOWN", "Baixo", GUI_KEY_DOWN },
    { "HOME", "Home", GUI_KEY_HOME }, { "END", "End", GUI_KEY_END },
    { "DELETE", "Del", GUI_KEY_DELETE }, { "INSERT", "Ins", GUI_KEY_INSERT },
    { "PAGE_UP", "PgUp", GUI_KEY_PAGE_UP }, { "PAGE_DOWN", "PgDn", GUI_KEY_PAGE_DOWN },
};

static unsigned int parse_key(span_t s)
{
    int n;
    if (s.length == 1 && s.start[0] > ' ' && (uint8_t)s.start[0] < 0x7f) return (uint8_t)lower(s.start[0]);
    for (size_t i = 0; i < sizeof(key_names) / sizeof(key_names[0]); ++i)
        if (is(s, key_names[i].name)) return key_names[i].key;
    if (s.length > 1 && lower(s.start[0]) == 'f' &&
        number((span_t){ s.start + 1, s.length - 1 }, 1, 12, &n)) return (unsigned int)(GUI_KEY_F1 + n - 1);
    return 0;
}

enum { ARG_NONE, ARG_TEXT, ARG_DIRECTION, ARG_WORKSPACE, ARG_DELTA };
static const struct { const char *name; uint8_t action, argument; } actions[] = {
    { "exec", GUI_ACTION_EXEC, ARG_TEXT }, { "killactive", GUI_ACTION_CLOSE, ARG_NONE },
    { "togglefloating", GUI_ACTION_FLOAT, ARG_NONE }, { "fullscreen", GUI_ACTION_FULLSCREEN, ARG_NONE },
    { "togglesplit", GUI_ACTION_SPLIT, ARG_NONE }, { "minimize", GUI_ACTION_MINIMIZE, ARG_NONE },
    { "movefocus", GUI_ACTION_FOCUS, ARG_DIRECTION }, { "movewindow", GUI_ACTION_MOVE, ARG_DIRECTION },
    { "resizeactive", GUI_ACTION_RESIZE, ARG_DELTA }, { "cyclenext", GUI_ACTION_CYCLE, ARG_NONE },
    { "workspace", GUI_ACTION_WORKSPACE, ARG_WORKSPACE },
    { "movetoworkspace", GUI_ACTION_TO_WORKSPACE, ARG_WORKSPACE },
    { "movetoworkspacesilent", GUI_ACTION_TO_WORKSPACE_SILENT, ARG_WORKSPACE },
    { "menu", GUI_ACTION_MENU, ARG_NONE }, { "config", GUI_ACTION_CONFIG, ARG_NONE },
    { "reload", GUI_ACTION_RELOAD, ARG_NONE }, { "exit", GUI_ACTION_EXIT, ARG_NONE },
};

static const char *parse_bind(gui_config_t *config, span_t value)
{
    gui_bind_t bind = { 0 };
    span_t mods = cut(&value, ','), key = cut(&value, ','), action = cut(&value, ',');
    int has_mod = 0, n, m;
    while (mods.length) {
        span_t word = cut(&mods, ' ');
        if (is(word, "MOD") || is(word, "$mod") || is(word, "$mainMod")) has_mod = 1;
        else if (is(word, "SHIFT")) bind.mods |= GUI_BIND_SHIFT;
        else if (is(word, "CTRL")) bind.mods |= GUI_BIND_CTRL;
        else if (word.length) return "use MOD, SHIFT e CTRL";
    }
    if (!has_mod) return "o atalho precisa de MOD";
    bind.key = (uint8_t)parse_key(key);
    if (!bind.key) return "tecla desconhecida";
    int argument = -1;
    for (size_t i = 0; i < sizeof(actions) / sizeof(actions[0]); ++i)
        if (is(action, actions[i].name)) { bind.action = actions[i].action; argument = actions[i].argument; }
    switch (argument) {
    case ARG_NONE: break;
    case ARG_TEXT:
        if (!value.length || value.length >= sizeof(bind.text)) return "comando vazio ou longo demais";
        for (size_t i = 0; i < value.length; ++i) bind.text[i] = value.start[i];
        break;
    case ARG_DIRECTION:
        if (value.length != 1) return "a direcao e l, r, u ou d";
        switch (lower(value.start[0])) {
        case 'l': bind.a = TILE_LEFT; break;
        case 'r': bind.a = TILE_RIGHT; break;
        case 'u': bind.a = TILE_UP; break;
        case 'd': bind.a = TILE_DOWN; break;
        default: return "a direcao e l, r, u ou d";
        }
        break;
    case ARG_WORKSPACE:
        bind.relative = value.length && (value.start[0] == '+' || value.start[0] == '-');
        if (!number(value, bind.relative ? -TILE_WORKSPACES : 1, TILE_WORKSPACES, &n))
            return "area de trabalho de 1 a 10";
        bind.a = (int16_t)n;
        break;
    case ARG_DELTA: {
        span_t first = cut(&value, ' ');
        if (!number(first, -2000, 2000, &n) || !number(value, -2000, 2000, &m))
            return "use dois numeros, como 40 0";
        bind.a = (int16_t)n; bind.b = (int16_t)m;
        break;
    }
    default: return "acao desconhecida";
    }
    /* A última linha com a mesma combinação vale. */
    int slot = 0;
    while (slot < config->bind_count &&
           (config->binds[slot].mods != bind.mods || config->binds[slot].key != bind.key)) ++slot;
    if (slot == GUI_CONFIG_BINDS) return "atalhos demais";
    if (slot == config->bind_count) ++config->bind_count;
    config->binds[slot] = bind;
    return 0;
}

static const char *parse_mod(gui_config_t *config, span_t value)
{
    int keys = 0;
    while (value.length) {
        span_t word = cut(&value, ' ');
        if (is(word, "SUPER")) keys |= GUI_KEY_SUPER;
        else if (is(word, "ALT")) keys |= GUI_KEY_ALT;
        else if (word.length) return "use SUPER, ALT ou SUPER ALT";
    }
    if (!keys) return "use SUPER, ALT ou SUPER ALT";
    config->mod_keys = keys;
    return 0;
}

static const char *parse_line(gui_config_t *config, span_t name, span_t value)
{
    const struct { const char *name; int *value, high; } numbers[] = {
        { "gaps_in", &config->gaps_in, 60 }, { "gaps_out", &config->gaps_out, 100 },
        { "border_size", &config->border_size, 10 }, { "rounding", &config->rounding, 24 },
        { "titlebar", &config->titlebar, 1 }, { "follow_mouse", &config->follow_mouse, 1 },
    };
    for (size_t i = 0; i < sizeof(numbers) / sizeof(numbers[0]); ++i)
        if (is(name, numbers[i].name))
            return number(value, 0, numbers[i].high, numbers[i].value) ? 0 : "numero fora do limite";
    if (is(name, "bind")) return parse_bind(config, value);
    if (is(name, "mod") || is(name, "$mod") || is(name, "$mainMod")) return parse_mod(config, value);
    if (is(name, "layout")) {
        if (is(value, "dwindle")) config->tiling = 1;
        else if (is(value, "floating")) config->tiling = 0;
        else return "layout e dwindle ou floating";
        return 0;
    }
    if (is(name, "dock")) {
        if (is(value, "auto")) config->dock = GUI_DOCK_AUTO;
        else if (is(value, "on") || is(value, "1")) config->dock = GUI_DOCK_ON;
        else if (is(value, "off") || is(value, "0")) config->dock = GUI_DOCK_OFF;
        else return "dock e auto, on ou off";
        return 0;
    }
    if (is(name, "active_border")) return parse_color(value, &config->active_border) ? 0 : "cor invalida";
    if (is(name, "inactive_border")) return parse_color(value, &config->inactive_border) ? 0 : "cor invalida";
    return "opcao desconhecida";
}

static void parse_text(gui_config_t *config, const char *text, size_t length)
{
    const char *end = text + length;
    for (int line = 1; text < end; ++line) {
        const char *stop = text;
        while (stop < end && *stop != '\n') ++stop;
        const char *comment = text;
        while (comment < stop && *comment != '#') ++comment;
        span_t value = trim(text, comment);
        if (value.length) {
            size_t whole = value.length;
            span_t name = cut(&value, '=');
            const char *error = name.length == whole ? "falta o sinal de igual" : parse_line(config, name, value);
            if (error && !config->error_line) { config->error_line = line; config->error = error; }
        }
        text = stop < end ? stop + 1 : end;
    }
}

static size_t text_length(const char *text) { size_t n = 0; while (text[n]) ++n; return n; }

void gui_config_parse(gui_config_t *config, const char *text, size_t length)
{
    config->bind_count = config->error_line = 0;
    config->error = 0;
    parse_text(config, gui_config_default, text_length(gui_config_default));
    if (!text) return;
    config->bind_count = 0;
    parse_text(config, text, length);
    if (config->bind_count) return;
    /* Sem atalhos não haveria como abrir a configuração: ficam os iniciais. */
    static gui_config_t initial;
    gui_config_parse(&initial, 0, 0);
    config->bind_count = initial.bind_count;
    for (int i = 0; i < initial.bind_count; ++i) config->binds[i] = initial.binds[i];
}

const gui_bind_t *gui_config_find(const gui_config_t *config, unsigned int mods, unsigned int key)
{
    for (int i = 0; i < config->bind_count; ++i)
        if (config->binds[i].mods == mods && config->binds[i].key == key) return &config->binds[i];
    return 0;
}

static size_t append(char *out, size_t capacity, size_t used, const char *text)
{
    while (*text && used + 1 < capacity) out[used++] = *text++;
    out[used] = 0;
    return used;
}

int gui_config_keys(const gui_config_t *config, int action, const char *text, char *out, size_t capacity)
{
    for (int i = 0; i < config->bind_count; ++i) {
        const gui_bind_t *bind = &config->binds[i];
        if (bind->action != action) continue;
        if (text && !is((span_t){ bind->text, text_length(bind->text) }, text)) continue;
        size_t used = append(out, capacity, 0, config->mod_keys & GUI_KEY_SUPER ? "Super+" : "Alt+");
        if (bind->mods & GUI_BIND_CTRL) used = append(out, capacity, used, "Ctrl+");
        if (bind->mods & GUI_BIND_SHIFT) used = append(out, capacity, used, "Shift+");
        for (size_t k = 0; k < sizeof(key_names) / sizeof(key_names[0]); ++k)
            if (key_names[k].key == bind->key) { append(out, capacity, used, key_names[k].label); return 1; }
        char name[4] = { 0 };
        if (bind->key >= GUI_KEY_F1) {
            int n = bind->key - GUI_KEY_F1 + 1;
            name[0] = 'F';
            if (n >= 10) { name[1] = '1'; name[2] = (char)('0' + n - 10); }
            else name[1] = (char)('0' + n);
        } else name[0] = bind->key >= 'a' && bind->key <= 'z' ? (char)(bind->key - 32) : (char)bind->key;
        append(out, capacity, used, name);
        return 1;
    }
    return 0;
}
