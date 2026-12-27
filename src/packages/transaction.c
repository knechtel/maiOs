#include <stddef.h>
#include <stdint.h>
#include "archpkg.h"
#include "ext4.h"
#include "pacman.h"
#include "transaction.h"

#define ITEM_LIMIT 256u
#define PATH_LIMIT 131072u
#define PATH_TABLE (PATH_LIMIT * 2u) /* potência de 2 */
#define PATH_TEXT (8u * 1024u * 1024u)
#define HOOK_LIMIT 256u
#define HOOK_TEXT 16384u
#define DATABASE "/var/lib/pacman/"
#define SCRIPT_FILE ".script.sh"
#define SCRIPTLET_FILE ".scriptlet"
#define TARGETS_FILE ".hook-targets"

extern void maios_busy_pump(void);

/* Um pacote ou arquivo que entra e sai na mesma transação é uma atualização. */
#define ADDED 1u
#define REMOVED 2u
#define CHOSEN 4u /* casou com o gatilho do hook em execução */

#define INSTALL 1u
#define UPGRADE 2u
#define REMOVE 4u

typedef struct {
    char name[64], version[96], old_version[96]; /* old_version vazia: não estava instalado */
    char archive[512];
    uint8_t removing, replace, flags;
} item_t;

typedef struct { uint32_t text; uint8_t flags; } path_t;

typedef struct {
    char name[128];
    uint8_t custom;   /* de /etc/pacman.d/hooks, que tem prioridade */
    uint8_t disabled; /* link para /dev/null */
    uint8_t triggered;
} hook_file_t;

typedef struct {
    uint8_t operations, package, first, count; /* targets[first..first+count) */
} trigger_t;

typedef struct {
    trigger_t triggers[32];
    const char *targets[128], *depends[16];
    unsigned int trigger_count, target_count, depend_count;
    const char *description, *exec;
    uint8_t post, has_when, abort_on_fail, needs_targets;
} hook_t;

static transaction_ui_t ui;
static item_t items[ITEM_LIMIT];
static size_t item_count;
static int last_error;
static const char *failed_package;

/* Os arquivos da transação, sem repetição. */
static path_t paths[PATH_LIMIT];
static uint32_t path_count, path_table[PATH_TABLE]; /* índice + 1; 0: vazio */
static char path_text[PATH_TEXT];
static uint32_t path_text_size;
static uint8_t paths_truncated;

static hook_file_t hook_files[HOOK_LIMIT];
static size_t hook_file_count;
static char hook_text[HOOK_TEXT];
static hook_t hook;
static char script[HOOK_TEXT * 4u + 4096u];
static size_t script_size;
static uint8_t script_overflow;

int transaction_last_error(void) { return last_error; }
const char *transaction_failed_package(void) { return failed_package ? failed_package : ""; }
size_t transaction_count(void) { return item_count; }

static size_t text_length(const char *text)
{
    size_t n = 0;
    while (text[n]) ++n;
    return n;
}

static int text_equal(const char *left, const char *right)
{
    while (*left && *left == *right) { ++left; ++right; }
    return *left == *right;
}

static int copy_text(char *to, size_t capacity, const char *from)
{
    size_t n = text_length(from);
    if (n >= capacity) { to[0] = 0; return 0; }
    for (size_t i = 0; i <= n; ++i) to[i] = from[i];
    return 1;
}

static void print_number(size_t value)
{
    char digits[24];
    size_t at = sizeof(digits) - 1;
    digits[at] = 0;
    do { digits[--at] = (char)('0' + value % 10u); value /= 10u; } while (value);
    ui.print(digits + at);
}

static int fail(int error, const char *package)
{
    last_error = error;
    failed_package = package;
    return 0;
}

/* ---- Arquivos da transação ----------------------------------------------- */

static void clear_paths(void)
{
    path_count = path_text_size = 0;
    paths_truncated = 0;
    for (size_t i = 0; i < PATH_TABLE; ++i) path_table[i] = 0;
}

/* context aponta para ADDED ou REMOVED. */
static void remember_path(const char *path, void *context)
{
    uint8_t flag = *(const uint8_t *)context;
    uint32_t hash = 2166136261u;
    size_t length = 0;
    for (; path[length]; ++length) hash = (hash ^ (uint8_t)path[length]) * 16777619u;
    uint32_t slot = hash & (PATH_TABLE - 1u);
    for (; path_table[slot]; slot = (slot + 1u) & (PATH_TABLE - 1u)) {
        path_t *known = &paths[path_table[slot] - 1u];
        if (text_equal(path_text + known->text, path)) { known->flags |= flag; return; }
    }
    if (path_count == PATH_LIMIT || length + 1 > PATH_TEXT - path_text_size) { paths_truncated = 1; return; }
    paths[path_count] = (path_t){ .text = path_text_size, .flags = flag };
    for (size_t i = 0; i <= length; ++i) path_text[path_text_size++] = path[i];
    path_table[slot] = ++path_count;
}

/* ---- Scripts ------------------------------------------------------------- */

static void script_add(const char *text)
{
    while (*text) {
        if (script_size == sizeof(script)) { script_overflow = 1; return; }
        script[script_size++] = *text++;
    }
}

/* Uma palavra entre aspas simples. */
static void script_quote(const char *text)
{
    script_add("'");
    for (; *text; ++text) {
        const char one[2] = { *text, 0 };
        script_add(*text == '\'' ? "'\\''" : one);
    }
    script_add("'");
}

static void script_begin(void)
{
    script_size = 0;
    script_overflow = 0;
    script_add("export PATH=/usr/local/sbin:/usr/local/bin:/usr/bin TERM=dumb\ncd /\n");
}

static int write_database_file(const char *name, const char *data, size_t size)
{
    char previous[512];
    if (!ext4_pwd(previous, sizeof(previous))) return 0;
    int ok = ext4_chdir(DATABASE) && ext4_write(name, (const uint8_t *)data, size);
    (void)ext4_chdir(previous);
    return ok;
}

static void remove_database_file(const char *name)
{
    char previous[512];
    if (!ext4_pwd(previous, sizeof(previous))) return;
    if (ext4_chdir(DATABASE) && ext4_entry_exists(name) == 1) (void)ext4_unlink(name);
    (void)ext4_chdir(previous);
}

/* 1 se o script terminou com sucesso. */
static int script_run(void)
{
    int status = -1;
    if (script_overflow || !write_database_file(SCRIPT_FILE, script, script_size))
        ui.print("erro: nao foi possivel gravar o script em " DATABASE "\n");
    else {
        status = ui.run(DATABASE SCRIPT_FILE);
        if (status > 0) {
            ui.print("erro: o comando falhou (codigo ");
            print_number((size_t)status);
            ui.print(")\n");
        }
    }
    remove_database_file(SCRIPT_FILE);
    return status == 0;
}

/* Muitos .INSTALL comparam versões com o vercmp, que no Arch vem com o pacman. */
static const char vercmp_function[] =
    "type -P vercmp >/dev/null || {\n"
    "_vercmp_part() {\n"
    "  local LC_ALL=C a=$1 b=$2 x y\n"
    "  REPLY=0\n"
    "  [[ $a == \"$b\" ]] && return\n"
    "  while [[ -n $a && -n $b ]]; do\n"
    "    x=${a%%[a-zA-Z0-9]*} y=${b%%[a-zA-Z0-9]*}\n"
    "    a=${a#\"$x\"} b=${b#\"$y\"}\n"
    "    [[ -n $a && -n $b ]] || break\n"
    "    (( ${#x} == ${#y} )) || { REPLY=$(( ${#x} < ${#y} ? -1 : 1 )); return; }\n"
    "    if [[ $a == [0-9]* ]]; then\n"
    "      x=${a%%[!0-9]*} y=${b%%[!0-9]*}\n"
    "      [[ -n $y ]] || { REPLY=1; return; }\n"
    "      a=${a#\"$x\"} b=${b#\"$y\"}\n"
    "      x=${x#\"${x%%[!0]*}\"} y=${y#\"${y%%[!0]*}\"}\n"
    "      (( ${#x} == ${#y} )) || { REPLY=$(( ${#x} < ${#y} ? -1 : 1 )); return; }\n"
    "    else\n"
    "      x=${a%%[!a-zA-Z]*} y=${b%%[!a-zA-Z]*}\n"
    "      [[ -n $y ]] || { REPLY=-1; return; }\n"
    "      a=${a#\"$x\"} b=${b#\"$y\"}\n"
    "    fi\n"
    "    [[ $x == \"$y\" ]] || { [[ $x < $y ]] && REPLY=-1 || REPLY=1; return; }\n"
    "  done\n"
    "  [[ -z $a && -z $b ]] && return\n"
    "  if [[ $a == [a-zA-Z]* || ( -z $a && $b != [a-zA-Z]* ) ]]; then REPLY=-1; else REPLY=1; fi\n"
    "}\n"
    "vercmp() {\n"
    "  local a=$1 b=$2 ea=0 eb=0 ra= rb=\n"
    "  [[ $a =~ ^[0-9]*: ]] && { ea=${a%%:*}; a=${a#*:}; }\n"
    "  [[ $b =~ ^[0-9]*: ]] && { eb=${b%%:*}; b=${b#*:}; }\n"
    "  [[ $a == *-* ]] && { ra=${a##*-}; a=${a%-*}; }\n"
    "  [[ $b == *-* ]] && { rb=${b##*-}; b=${b%-*}; }\n"
    "  _vercmp_part \"${ea:-0}\" \"${eb:-0}\"\n"
    "  (( REPLY )) || _vercmp_part \"$a\" \"$b\"\n"
    "  (( REPLY )) || [[ -z $ra || -z $rb ]] || _vercmp_part \"$ra\" \"$rb\"\n"
    "  echo \"$REPLY\"\n"
    "}\n"
    "}\n";

static int contains(const char *text, const char *word)
{
    size_t length = text_length(word);
    for (; *text; ++text) {
        size_t i = 0;
        while (i < length && text[i] == word[i]) ++i;
        if (i == length) return 1;
    }
    return 0;
}

/* Chama uma função do .INSTALL carregado no archpkg. Como no pacman, uma falha é
 * relatada e a transação continua. */
static void run_scriptlet(const char *function, const char *version, const char *old_version)
{
    const char *text = archpkg_scriptlet();
    if (ui.skip_scriptlets || !text || !contains(text, function)) return;
    if (!write_database_file(SCRIPTLET_FILE, text, text_length(text))) {
        ui.print("erro: nao foi possivel gravar o .INSTALL em " DATABASE "\n");
        return;
    }
    script_begin();
    script_add("exec </dev/null\n");
    if (contains(text, "vercmp")) script_add(vercmp_function);
    script_add(". " DATABASE SCRIPTLET_FILE "\n");
    script_add(function);
    script_add(" ");
    script_quote(version);
    if (old_version) { script_add(" "); script_quote(old_version); }
    script_add("\n");
    (void)script_run();
    remove_database_file(SCRIPTLET_FILE);
}

/* ---- Hooks: leitura ------------------------------------------------------ */

/* fnmatch(3) sem opções: '*' e '?' também casam com '/'. */
static int glob_match(const char *pattern, const char *text)
{
    const char *star = 0, *resume = 0;
    for (;;) {
        const char *next = pattern;
        int match = 0;
        if (*pattern == '*') { star = ++pattern; resume = text; continue; }
        if (!*text) return !*pattern;
        if (*pattern == '?') { match = 1; next = pattern + 1; }
        else if (*pattern == '[') {
            const char *p = pattern + 1;
            int inverted = *p == '!' || *p == '^', found = 0;
            if (inverted) ++p;
            for (const char *first = p; *p && (*p != ']' || p == first); ++p) {
                char low = *p == '\\' && p[1] ? *++p : *p, high = low;
                if (p[1] == '-' && p[2] && p[2] != ']') {
                    p += 2;
                    high = *p == '\\' && p[1] ? *++p : *p;
                }
                if (*text >= low && *text <= high) found = 1;
            }
            if (*p) { match = found != inverted; next = p + 1; }
            else { match = *text == '['; next = pattern + 1; } /* sem o ']' */
        } else if (*pattern) {
            if (*pattern == '\\' && pattern[1]) ++pattern;
            match = *pattern == *text;
            next = pattern + 1;
        }
        if (match) { pattern = next; ++text; continue; }
        if (!star) return 0;
        pattern = star;
        text = ++resume;
    }
}

/* O último alvo que casa decide; os que começam com '!' excluem. */
static int targets_match(const trigger_t *trigger, const char *text)
{
    for (unsigned int i = trigger->count; i-- > 0;) {
        const char *pattern = hook.targets[trigger->first + i];
        int inverted = *pattern == '!';
        if (glob_match(pattern + inverted, text)) return !inverted;
    }
    return 0;
}

static char *trim(char *text)
{
    while (*text == ' ' || *text == '\t') ++text;
    size_t n = text_length(text);
    while (n && (text[n - 1] == ' ' || text[n - 1] == '\t' || text[n - 1] == '\r')) text[--n] = 0;
    return text;
}

/* Preenche hook a partir de hook_text; 0 se o arquivo não vale. */
static int parse_hook(void)
{
    enum { NONE, TRIGGER, ACTION } section = NONE;
    trigger_t *trigger = 0;
    int has_type = 0;
    hook = (hook_t){0};
    for (char *line = hook_text; line;) {
        char *next = line;
        while (*next && *next != '\n') ++next;
        if (*next) *next++ = 0; else next = 0;
        char *key = trim(line);
        line = next;
        if (!*key || *key == '#') continue;
        if (*key == '[') {
            if (trigger && (!has_type || !trigger->operations || !trigger->count)) return 0;
            trigger = 0;
            if (text_equal(key, "[Trigger]")) {
                if (hook.trigger_count == sizeof(hook.triggers) / sizeof(hook.triggers[0])) return 0;
                section = TRIGGER;
                has_type = 0;
                trigger = &hook.triggers[hook.trigger_count++];
                trigger->first = (uint8_t)hook.target_count;
            } else if (text_equal(key, "[Action]")) section = ACTION;
            else return 0;
            continue;
        }
        char *value = key;
        while (*value && *value != '=') ++value;
        if (*value) { *value++ = 0; value = trim(value); } else value = 0;
        key = trim(key);
        if (section == TRIGGER && value) {
            if (text_equal(key, "Operation")) {
                if (text_equal(value, "Install")) trigger->operations |= INSTALL;
                else if (text_equal(value, "Upgrade")) trigger->operations |= UPGRADE;
                else if (text_equal(value, "Remove")) trigger->operations |= REMOVE;
                else return 0;
            } else if (text_equal(key, "Type")) {
                has_type = 1;
                if (text_equal(value, "Package")) trigger->package = 1;
                else if (text_equal(value, "Path") || text_equal(value, "File")) trigger->package = 0;
                else return 0;
            } else if (text_equal(key, "Target")) {
                if (hook.target_count == sizeof(hook.targets) / sizeof(hook.targets[0])) return 0;
                hook.targets[hook.target_count++] = value;
                ++trigger->count;
            } else return 0;
        } else if (section == ACTION) {
            if (text_equal(key, "NeedsTargets")) hook.needs_targets = 1;
            else if (text_equal(key, "AbortOnFail")) hook.abort_on_fail = 1;
            else if (!value) return 0;
            else if (text_equal(key, "Description")) hook.description = value;
            else if (text_equal(key, "Exec")) hook.exec = value;
            else if (text_equal(key, "When")) {
                hook.has_when = 1;
                if (text_equal(value, "PostTransaction")) hook.post = 1;
                else if (!text_equal(value, "PreTransaction")) return 0;
            } else if (text_equal(key, "Depends")) {
                if (hook.depend_count == sizeof(hook.depends) / sizeof(hook.depends[0])) return 0;
                hook.depends[hook.depend_count++] = value;
            } else return 0;
        } else return 0;
    }
    if (trigger && (!has_type || !trigger->operations || !trigger->count)) return 0;
    return hook.trigger_count && hook.has_when && hook.exec && *hook.exec;
}

static const char *hook_directory(const hook_file_t *file)
{
    return file->custom ? "/etc/pacman.d/hooks" : "/usr/share/libalpm/hooks";
}

/* Lê e interpreta; 0 se não existe mais ou é inválido (e, com warn, avisa). */
static int load_hook(const hook_file_t *file, int warn)
{
    char path[192];
    const char *directory = hook_directory(file);
    size_t n = text_length(directory);
    (void)copy_text(path, sizeof(path), directory);
    path[n++] = '/';
    (void)copy_text(path + n, sizeof(path) - n, file->name);
    uint32_t size = 0;
    if (!ext4_read_start(path, &size)) return 0; /* apagado por este mesmo pacote */
    int ok = size < sizeof(hook_text);
    for (uint32_t offset = 0; ok && offset < size; offset += 1024u) {
        uint8_t block[1024];
        uint32_t count = size - offset < 1024u ? size - offset : 1024u;
        if (!ext4_read_block(offset / 1024u, block)) ok = 0;
        for (uint32_t i = 0; ok && i < count; ++i) hook_text[offset + i] = (char)block[i];
    }
    ext4_read_end();
    if (ok) {
        hook_text[size] = 0;
        ok = parse_hook();
    }
    if (!ok && warn) { ui.print("aviso: hook invalido ignorado: "); ui.print(path); ui.print("\n"); }
    return ok;
}

static void list_hook_directory(int custom)
{
    static ext4_entry_t entries[HOOK_LIMIT * 2u];
    char previous[512];
    hook_file_t probe = { .custom = (uint8_t)custom };
    if (!ext4_pwd(previous, sizeof(previous))) return;
    int count = ext4_chdir(hook_directory(&probe)) ? ext4_list(entries, sizeof(entries) / sizeof(entries[0])) : 0;
    if (count > (int)(sizeof(entries) / sizeof(entries[0]))) count = (int)(sizeof(entries) / sizeof(entries[0]));
    for (int i = 0; i < count; ++i) {
        const char *name = entries[i].name;
        size_t n = text_length(name);
        if (entries[i].directory || n < 6 || n >= sizeof(probe.name) || !text_equal(name + n - 5, ".hook")) continue;
        char target[256];
        int disabled = ext4_entry_type(name) == 3 && ext4_readlink(name, target, sizeof(target)) &&
                       text_equal(target, "/dev/null");
        size_t at = 0;
        while (at < hook_file_count && !text_equal(hook_files[at].name, name)) ++at;
        if (at == HOOK_LIMIT) { ui.print("aviso: hooks demais; o resto foi ignorado\n"); break; }
        if (at == hook_file_count) ++hook_file_count;
        hook_files[at] = (hook_file_t){ .custom = (uint8_t)custom, .disabled = (uint8_t)disabled };
        (void)copy_text(hook_files[at].name, sizeof(hook_files[at].name), name);
    }
    (void)ext4_chdir(previous);
}

/* Em ordem alfabética, sem contar o ".hook". */
static int hook_before(const char *left, const char *right)
{
    size_t left_length = text_length(left) - 5u, right_length = text_length(right) - 5u, i = 0;
    while (i < left_length && i < right_length && left[i] == right[i]) ++i;
    if (i == left_length || i == right_length) return left_length < right_length;
    return (uint8_t)left[i] < (uint8_t)right[i];
}

static void list_hooks(void)
{
    hook_file_count = 0;
    list_hook_directory(0);
    list_hook_directory(1);
    for (size_t i = 1; i < hook_file_count; ++i)
        for (size_t k = i; k && hook_before(hook_files[k].name, hook_files[k - 1u].name); --k) {
            hook_file_t swap = hook_files[k];
            hook_files[k] = hook_files[k - 1u];
            hook_files[k - 1u] = swap;
        }
}

/* ---- Hooks: gatilhos ----------------------------------------------------- */

static unsigned int operation_of(uint8_t flags)
{
    return (flags & (ADDED | REMOVED)) == (ADDED | REMOVED) ? UPGRADE : flags & ADDED ? INSTALL : REMOVE;
}

/* Algum gatilho de hook casa com a transação? Com choose, marca os alvos. */
static int hook_matches(int choose)
{
    int any = 0;
    for (unsigned int t = 0; t < hook.trigger_count; ++t) {
        const trigger_t *trigger = &hook.triggers[t];
        for (size_t i = 0; trigger->package && i < item_count; ++i) {
            if (!(operation_of(items[i].flags) & trigger->operations) ||
                !targets_match(trigger, items[i].name)) continue;
            any = 1;
            if (!choose) return 1;
            items[i].flags |= CHOSEN;
        }
        for (uint32_t i = 0; !trigger->package && i < path_count; ++i) {
            if (!(i & 4095u)) maios_busy_pump();
            if (!(operation_of(paths[i].flags) & trigger->operations) ||
                !targets_match(trigger, path_text + paths[i].text)) continue;
            any = 1;
            if (!choose) return 1;
            paths[i].flags |= CHOSEN;
        }
    }
    return any;
}

/* Antes da transação só se conhecem os arquivos das versões instaladas. Listar os
 * dos pacotes novos custa descompactá-los: só quando um hook depende disso. */
static int needs_new_paths(void)
{
    int adding = 0, upgrading = 0;
    for (size_t i = 0; i < item_count; ++i) {
        if (items[i].flags & ADDED) adding = 1;
        if (operation_of(items[i].flags) == UPGRADE) upgrading = 1;
    }
    for (size_t h = 0; adding && h < hook_file_count; ++h) {
        if (hook_files[h].disabled || !load_hook(&hook_files[h], 0) || hook.post) continue;
        for (unsigned int t = 0; t < hook.trigger_count; ++t) {
            const trigger_t *trigger = &hook.triggers[t];
            if (trigger->package) continue;
            if (trigger->operations & (INSTALL | UPGRADE)) return 1;
            /* Remove: os que a versão nova mantém não contam. */
            for (uint32_t i = 0; upgrading && i < path_count; ++i)
                if (targets_match(trigger, path_text + paths[i].text)) return 1;
        }
    }
    return 0;
}

/* ---- Hooks: execução ----------------------------------------------------- */

/* Separa Exec em palavras como o pacman (aspas e \) e as passa para o script. */
static void script_add_command(const char *text)
{
    static char word[HOOK_TEXT];
    for (;;) {
        while (*text == ' ' || *text == '\t') ++text;
        if (!*text) break;
        size_t n = 0;
        char quote = 0;
        for (; *text && (quote || (*text != ' ' && *text != '\t')); ++text) {
            if (quote ? *text == quote : *text == '\'' || *text == '"') { quote = quote ? 0 : *text; continue; }
            if (*text == '\\' && text[1] && (!quote || text[1] == quote)) ++text;
            word[n++] = *text;
        }
        word[n] = 0;
        script_add(" ");
        script_quote(word);
    }
}

typedef struct {
    uint8_t block[1024];
    uint32_t used, index, total;
    int ok;
} file_writer_t;

static void writer_add(file_writer_t *writer, const char *text)
{
    for (; *text && writer->ok; ++text) {
        writer->block[writer->used++] = (uint8_t)*text;
        ++writer->total;
        if (writer->used < sizeof(writer->block)) continue;
        writer->ok = ext4_write_block(writer->index++, writer->block, writer->used);
        writer->used = 0;
    }
}

/* Grava os alvos marcados, um por linha, para a entrada do hook. */
static int write_targets(void)
{
    char previous[512];
    file_writer_t writer = { .ok = 1 };
    if (!ext4_pwd(previous, sizeof(previous))) return 0;
    if (!ext4_chdir(DATABASE) || !ext4_write_begin(TARGETS_FILE)) { (void)ext4_chdir(previous); return 0; }
    for (size_t i = 0; i < item_count; ++i)
        if (items[i].flags & CHOSEN) { writer_add(&writer, items[i].name); writer_add(&writer, "\n"); }
    for (uint32_t i = 0; i < path_count; ++i)
        if (paths[i].flags & CHOSEN) { writer_add(&writer, path_text + paths[i].text); writer_add(&writer, "\n"); }
    if (writer.ok && writer.used) writer.ok = ext4_write_block(writer.index, writer.block, writer.used);
    if (!ext4_write_finish(writer.ok ? writer.total : 0)) writer.ok = 0;
    (void)ext4_chdir(previous);
    return writer.ok;
}

static void clear_chosen(void)
{
    for (size_t i = 0; i < item_count; ++i) items[i].flags &= (uint8_t)~CHOSEN;
    for (uint32_t i = 0; i < path_count; ++i) paths[i].flags &= (uint8_t)~CHOSEN;
}

/* "glibc>=2.40" está instalado (ou é fornecido por alguém)? A versão não conta. */
static int dependency_installed(const char *dependency)
{
    char name[64], provider[64];
    size_t n = 0;
    while (dependency[n] && dependency[n] != '<' && dependency[n] != '>' && dependency[n] != '=' &&
           n + 1 < sizeof(name)) { name[n] = dependency[n]; ++n; }
    name[n] = 0;
    return pacman_package_installed(name) > 0 || pacman_provider(name, provider, sizeof(provider)) > 0;
}

static int run_hook(void)
{
    for (unsigned int i = 0; i < hook.depend_count; ++i)
        if (!dependency_installed(hook.depends[i])) {
            ui.print("erro: o hook precisa do pacote ");
            ui.print(hook.depends[i]);
            ui.print("\n");
            return 0;
        }
    script_begin();
    if (hook.needs_targets) {
        (void)hook_matches(1);
        int written = write_targets();
        clear_chosen();
        if (!written) { ui.print("erro: nao foi possivel gravar os alvos do hook\n"); return 0; }
        script_add("exec <" DATABASE TARGETS_FILE "\n");
    } else script_add("exec </dev/null\n");
    script_add("exec");
    script_add_command(hook.exec);
    script_add("\n");
    int ok = script_run();
    if (hook.needs_targets) remove_database_file(TARGETS_FILE);
    return ok;
}

/* 0 só se um hook PreTransaction com AbortOnFail falhou. */
static int run_hooks(int post)
{
    size_t total = 0, position = 0;
    for (size_t i = 0; i < hook_file_count; ++i) {
        hook_files[i].triggered = !hook_files[i].disabled && load_hook(&hook_files[i], post) &&
                                  hook.post == post && hook_matches(0);
        total += hook_files[i].triggered;
    }
    if (!total) return 1;
    ui.print(post ? ":: Executando os hooks de pos-transacao...\n" : ":: Executando os hooks de pre-transacao...\n");
    for (size_t i = 0; i < hook_file_count; ++i) {
        if (!hook_files[i].triggered) continue;
        ui.print("("); print_number(++position); ui.print("/"); print_number(total); ui.print(") ");
        if (!load_hook(&hook_files[i], 0)) { ui.print("\n"); continue; }
        ui.print(hook.description ? hook.description : hook_files[i].name);
        ui.print("\n");
        if (!run_hook() && !post && hook.abort_on_fail) {
            ui.print("erro: transacao cancelada pelo hook ");
            ui.print(hook_files[i].name);
            ui.print("\n");
            return 0;
        }
    }
    return 1;
}

/* ---- Transação ----------------------------------------------------------- */

void transaction_begin(const transaction_ui_t *interface)
{
    ui = *interface;
    item_count = 0;
    last_error = TRANSACTION_ERROR_NONE;
    failed_package = 0;
}

int transaction_install(const char *name, const char *archive_path, int replace)
{
    if (item_count == ITEM_LIMIT) return 0;
    item_t *item = &items[item_count];
    *item = (item_t){ .replace = replace != 0, .flags = ADDED };
    if ((name && !copy_text(item->name, sizeof(item->name), name)) ||
        !copy_text(item->archive, sizeof(item->archive), archive_path)) return 0;
    ++item_count;
    return 1;
}

int transaction_remove(const char *name)
{
    if (item_count == ITEM_LIMIT) return 0;
    item_t *item = &items[item_count];
    *item = (item_t){ .removing = 1, .flags = REMOVED };
    if (!copy_text(item->name, sizeof(item->name), name)) return 0;
    ++item_count;
    return 1;
}

static int install_item(item_t *item)
{
    char name[64];
    if (!archpkg_open(item->archive)) return fail(TRANSACTION_ERROR_EXTRACT, item->name);
    if (!archpkg_package_info(name, sizeof(name), item->version, sizeof(item->version)) ||
        !text_equal(name, item->name)) return fail(TRANSACTION_ERROR_PACKAGE_INFO, item->name);
    const char *old = item->old_version[0] ? item->old_version : 0;
    run_scriptlet(old ? "pre_upgrade" : "pre_install", item->version, old);
    if (old && item->replace &&
        (!archpkg_remove_files(item->name) || pacman_unregister(item->name) < 0))
        return fail(TRANSACTION_ERROR_REMOVE_OLD, item->name);
    if (!archpkg_extract()) return fail(TRANSACTION_ERROR_EXTRACT, item->name);
    if (pacman_register_arch(item->name, item->version) < 0 || pacman_package_installed(item->name) <= 0)
        return fail(TRANSACTION_ERROR_REGISTER, item->name);
    uint8_t flag = ADDED;
    (void)pacman_visit_files(item->name, remember_path, &flag);
    run_scriptlet(old ? "post_upgrade" : "post_install", item->version, old);
    archpkg_close();
    if (ui.installed) ui.installed(item->name, item->version);
    return 1;
}

static int remove_item(const item_t *item)
{
    (void)archpkg_load_scriptlet(item->name);
    run_scriptlet("pre_remove", item->old_version, 0);
    if (pacman_remove(item->name) != 1) return fail(TRANSACTION_ERROR_REMOVE, item->name);
    run_scriptlet("post_remove", item->old_version, 0); /* o texto continua na memória */
    return 1;
}

/* Nome de cada pacote, versão instalada e arquivos dela. */
static int examine_items(void)
{
    for (size_t i = 0; i < item_count; ++i) {
        item_t *item = &items[i];
        if (!item->name[0]) {
            if (!archpkg_open(item->archive)) return fail(TRANSACTION_ERROR_EXTRACT, item->archive);
            if (!archpkg_package_info(item->name, sizeof(item->name), item->version, sizeof(item->version)))
                return fail(TRANSACTION_ERROR_PACKAGE_INFO, item->archive);
        }
        int installed = pacman_installed_version(item->name, item->old_version, sizeof(item->old_version));
        if (installed < 0) return fail(TRANSACTION_ERROR_REGISTER, item->name);
        if (installed != 1) { item->old_version[0] = 0; continue; }
        item->flags |= REMOVED;
        uint8_t flag = REMOVED;
        (void)pacman_visit_files(item->name, remember_path, &flag);
    }
    return 1;
}

static int commit_items(void)
{
    if (!examine_items()) return 0;
    list_hooks();
    if (needs_new_paths())
        for (size_t i = 0; i < item_count; ++i) {
            uint8_t flag = ADDED;
            if (!items[i].removing && (!archpkg_open(items[i].archive) || !archpkg_list(remember_path, &flag)))
                return fail(TRANSACTION_ERROR_EXTRACT, items[i].name);
        }
    if (!run_hooks(0)) return fail(TRANSACTION_ERROR_HOOK, 0);
    for (size_t i = 0; i < item_count; ++i) {
        if (ui.starting) ui.starting(items[i].name, items[i].removing, i + 1u, item_count);
        if (!(items[i].removing ? remove_item(&items[i]) : install_item(&items[i]))) return 0;
    }
    list_hooks(); /* os pacotes podem ter trazido ou levado hooks */
    if (paths_truncated) ui.print("aviso: arquivos demais na transacao; algum hook pode nao rodar\n");
    (void)run_hooks(1);
    return 1;
}

int transaction_commit(void)
{
    last_error = TRANSACTION_ERROR_NONE;
    failed_package = 0;
    clear_paths();
    int ok = commit_items();
    archpkg_close();
    return ok;
}
