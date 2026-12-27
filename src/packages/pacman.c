#include <stddef.h>
#include <stdint.h>
#include "ext4.h"
#include "pacman.h"
#include "archpkg.h"

#define PACMAN_DB_FILE "local.db"
#define PACMAN_DB_LIMIT (64u * 1024u)
static char package_db[PACMAN_DB_LIMIT + 1];
static uint8_t package_file[PACMAN_DB_LIMIT];
static int database_error;

int pacman_last_database_error(void) { return database_error; }

static int valid_component(const char *text)
{
    if (!*text) return 0;
    if (text[0] == '.' && (text[1] == 0 || (text[1] == '.' && text[2] == 0))) return 0;
    for (; *text; ++text) {
        char c = *text;
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.' || c == '+')) return 0;
    }
    return 1;
}

static int read_current_file(const char *name, uint8_t *buffer, uint32_t capacity,
                             uint32_t *size)
{
    if (!ext4_read_start(name, size)) return 0;
    if (*size > capacity) { ext4_read_end(); return -1; }
    for (uint32_t offset = 0; offset < *size;) {
        uint8_t block[1024];
        uint32_t index = offset / 1024u;
        uint32_t count = *size - offset;
        if (count > 1024u) count = 1024u;
        if (!ext4_read_block(index, block)) { ext4_read_end(); return -1; }
        for (uint32_t i = 0; i < count; ++i) buffer[offset + i] = block[i];
        offset += count;
    }
    ext4_read_end();
    return 1;
}

static int package_is_installed(const char *name)
{
    uint32_t size = 0;
    if (!ext4_read_start(PACMAN_DB_FILE, &size)) {
        if (ext4_entry_exists(PACMAN_DB_FILE) == 0) return 0;
        database_error = 1;
        return -1;
    }
    if (size > PACMAN_DB_LIMIT) { database_error = 2; ext4_read_end(); return -1; }
    for (uint32_t offset = 0; offset < size;) {
        uint8_t block[1024];
        uint32_t index = offset / 1024u;
        uint32_t count = size - offset;
        if (count > 1024u) count = 1024u;
        if (!ext4_read_block(index, block)) { database_error = 3; ext4_read_end(); return -1; }
        for (uint32_t i = 0; i < count; ++i) package_db[offset + i] = (char)block[i];
        offset += count;
    }
    ext4_read_end();
    package_db[size] = 0;
    uint32_t at = 0;
    while (at < size) {
        uint32_t end = at;
        while (end < size && package_db[end] != '\n') end++;
        uint32_t name_length = 0;
        while (at + name_length < end && package_db[at + name_length] != ' ') name_length++;
        if (name_length == 0) { at = end + 1; continue; }
        uint32_t wanted_length = 0;
        while (name[wanted_length]) wanted_length++;
        if (name_length == wanted_length) {
            uint32_t i = 0;
            while (i < name_length && package_db[at + i] == name[i]) i++;
            if (i == name_length) return 1;
        }
        at = end + 1;
    }
    return 0;
}

static int name_equal(const char *left, const char *right)
{
    while (*left && *right && *left == *right) { left++; right++; }
    return *left == 0 && *right == 0;
}

static int ensure_dir(const char *name)
{
    if (ext4_chdir(name)) return 1;
    return ext4_mkdir(name) && ext4_chdir(name);
}

static int open_db(char *original, size_t capacity)
{
    if (!ext4_pwd(original, capacity) || !ext4_chdir("/")) return 0;
    if (!ensure_dir("var") || !ensure_dir("lib") || !ensure_dir("pacman")) {
        (void)ext4_chdir(original);
        return 0;
    }
    return 1;
}

static void close_db(const char *original)
{
    (void)ext4_chdir(original);
}

static int package_archive_header(uint32_t size, char *name, char *version,
                                  char *filename, uint32_t *payload_offset)
{
    static const char magic[] = "MAIOSPKG1 ";
    char header[160];
    uint32_t length = 0;
    while (length < size && length + 1 < sizeof(header) && package_file[length] != '\n') {
        header[length] = (char)package_file[length];
        length++;
    }
    if (length == size || length + 1 >= sizeof(header)) return 0;
    header[length] = 0;
    uint32_t i = 0;
    while (magic[i] && header[i] == magic[i]) i++;
    if (magic[i]) return 0;
    uint32_t out = 0;
    while (header[i] && header[i] != ' ' && out < 63) name[out++] = header[i++];
    if (!out || header[i++] != ' ') return 0;
    name[out] = 0;
    out = 0;
    while (header[i] && header[i] != ' ' && out < 63) version[out++] = header[i++];
    if (!out || header[i++] != ' ') return 0;
    version[out] = 0;
    out = 0;
    while (header[i] && out < 63) filename[out++] = header[i++];
    filename[out] = 0;
    if (header[i]) return 0;
    if (!valid_component(name) || !valid_component(version) || !valid_component(filename)) return 0;
    *payload_offset = length + 1;
    return 1;
}

int pacman_install_local(const char *archive_name)
{
    if (!valid_component(archive_name)) return -1;
    char original[1100], name[64], version[64], filename[64];
    if (!ext4_pwd(original, sizeof(original))) return -1;
    uint32_t archive_size = 0, payload_offset = 0;
    if (read_current_file(archive_name, package_file, sizeof(package_file), &archive_size) != 1 ||
        !package_archive_header(archive_size, name, version, filename, &payload_offset)) return -1;

    if (!open_db(original, sizeof(original))) return -1;
    int installed = package_is_installed(name);
    if (installed != 0) { close_db(original); return installed < 0 ? -1 : -2; }

    if (!ext4_chdir("/")) { close_db(original); return -1; }
    if (!ensure_dir("apps")) { close_db(original); return -1; }
    uint32_t existing_size;
    if (ext4_read_start(filename, &existing_size)) {
        ext4_read_end();
        close_db(original);
        return -3;
    }
    uint32_t payload_size = archive_size - payload_offset;
    if (!ext4_write(filename, package_file + payload_offset, payload_size)) {
        close_db(original);
        return -1;
    }
    if (!ext4_chdir("/var/lib/pacman")) {
        (void)ext4_chdir("/apps"); (void)ext4_unlink(filename);
        close_db(original);
        return -1;
    }
    uint32_t db_size = 0;
    int db_read = read_current_file(PACMAN_DB_FILE, (uint8_t *)package_db,
                                    PACMAN_DB_LIMIT, &db_size);
    if (db_read < 0) {
        (void)ext4_chdir("/apps"); (void)ext4_unlink(filename);
        close_db(original);
        return -1;
    }
    if (!db_read) db_size = 0;
    static const char space[] = " ";
    uint32_t n = 0; while (name[n]) n++;
    uint32_t v = 0; while (version[v]) v++;
    uint32_t f = 0; while (filename[f]) f++;
    if (db_size + n + v + f + 4 > PACMAN_DB_LIMIT) {
        (void)ext4_chdir("/apps"); (void)ext4_unlink(filename);
        close_db(original);
        return -1;
    }
    uint32_t at = db_size;
    if (at && package_db[at - 1] != '\n') package_db[at++] = '\n';
    for (uint32_t i = 0; i < n; ++i) package_db[at++] = name[i];
    package_db[at++] = space[0];
    for (uint32_t i = 0; i < v; ++i) package_db[at++] = version[i];
    package_db[at++] = space[0];
    for (uint32_t i = 0; i < f; ++i) package_db[at++] = filename[i];
    package_db[at++] = '\n';
    if (!ext4_write(PACMAN_DB_FILE, (const uint8_t *)package_db, at)) {
        (void)ext4_chdir("/apps"); (void)ext4_unlink(filename);
        close_db(original);
        return -1;
    }
    close_db(original);
    return 1;
}

int pacman_register_arch(const char *name, const char *version)
{
    if (!valid_component(name) || !version || !*version) return -1;
    uint32_t name_length = 0, version_length = 0;
    while (name[name_length]) ++name_length;
    while (version[version_length]) {
        char c = version[version_length];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.' || c == '+' || c == ':')) return -1;
        if (++version_length >= 96) return -1;
    }
    char original[1100];
    if (!ext4_pwd(original, sizeof(original)) || !open_db(original, sizeof(original))) return -1;
    int installed = package_is_installed(name);
    if (installed < 0) { close_db(original); return -1; }
    if (installed > 0) {
        /* Reinstalled over itself (pacman -U of another version): keep the record current. */
        close_db(original);
        char current[96];
        if (pacman_installed_version(name, current, sizeof(current)) == 1 &&
            !name_equal(current, version)) {
            if (pacman_unregister(name) != 1) return -1;
            return pacman_register_arch(name, version);
        }
        return 0;
    }
    uint32_t size = 0;
    int read_result = read_current_file(PACMAN_DB_FILE, (uint8_t *)package_db,
                                        PACMAN_DB_LIMIT, &size);
    if (read_result < 0 || size + name_length + version_length + 8 > PACMAN_DB_LIMIT) {
        close_db(original);
        return -1;
    }
    if (!read_result) size = 0;
    uint32_t at = size;
    if (at && package_db[at - 1] != '\n') package_db[at++] = '\n';
    for (uint32_t i = 0; i < name_length; ++i) package_db[at++] = name[i];
    package_db[at++] = ' ';
    for (uint32_t i = 0; i < version_length; ++i) package_db[at++] = version[i];
    package_db[at++] = ' ';
    package_db[at++] = '@'; package_db[at++] = 'a'; package_db[at++] = 'r';
    package_db[at++] = 'c'; package_db[at++] = 'h'; package_db[at++] = '\n';
    int ok = ext4_write(PACMAN_DB_FILE, (const uint8_t *)package_db, at);
    close_db(original);
    return ok ? 1 : -1;
}

int pacman_package_installed(const char *name)
{
    char original[1100];
    database_error = 0;
    if (!valid_component(name)) { database_error = 4; return -1; }
    for (uint8_t attempt = 0; attempt < 3; ++attempt) {
        if (!ext4_pwd(original, sizeof(original)) || !open_db(original, sizeof(original))) {
            database_error = 5;
            continue;
        }
        int result = package_is_installed(name);
        close_db(original);
        if (result >= 0) { database_error = 0; return result; }
    }
    return -1;
}

int pacman_remove(const char *package_name)
{
    if (!valid_component(package_name)) return -1;
    char original[1100];
    if (!ext4_pwd(original, sizeof(original)) || !open_db(original, sizeof(original))) return -1;
    uint32_t size = 0;
    int read_result = read_current_file(PACMAN_DB_FILE, (uint8_t *)package_db,
                                        PACMAN_DB_LIMIT, &size);
    if (read_result != 1) { close_db(original); return read_result < 0 ? -1 : 0; }

    uint32_t position = 0, output = 0;
    int found = 0, arch_package = 0;
    char filename[64] = {0};
    while (position < size) {
        uint32_t start = position;
        while (position < size && package_db[position] != '\n') position++;
        uint32_t end = position;
        if (position < size) position++;
        uint32_t first_space = start;
        while (first_space < end && package_db[first_space] != ' ') first_space++;
        uint32_t second_space = first_space + 1;
        while (second_space < end && package_db[second_space] != ' ') second_space++;
        uint32_t name_length = first_space - start, wanted_length = 0;
        while (package_name[wanted_length]) wanted_length++;
        int match = name_length == wanted_length;
        for (uint32_t i = 0; match && i < name_length; ++i)
            if (package_db[start + i] != package_name[i]) match = 0;
        if (match && first_space < end && second_space < end) {
            uint32_t file_length = end - second_space - 1;
            if (!file_length || file_length >= sizeof(filename)) {
                close_db(original);
                return -1;
            }
            for (uint32_t i = 0; i < file_length; ++i) filename[i] = package_db[second_space + 1 + i];
            filename[file_length] = 0;
            if (name_equal(filename, "@arch")) {
                if (!archpkg_remove_files(package_name)) {
                    close_db(original);
                    return -1;
                }
                arch_package = 1;
            }
            found = 1;
        } else {
            for (uint32_t i = start; i < position; ++i) package_file[output++] = (uint8_t)package_db[i];
        }
    }
    if (!found) { close_db(original); return 0; }
    int removed = arch_package ?
        ext4_chdir("/var/lib/pacman") && ext4_write(PACMAN_DB_FILE, package_file, output) :
        ext4_chdir("/apps") && ext4_unlink(filename) &&
        ext4_chdir("/var/lib/pacman") && ext4_write(PACMAN_DB_FILE, package_file, output);
    if (!removed) {
        close_db(original);
        return -1;
    }
    close_db(original);
    return 1;
}

int pacman_list_installed(void (*write)(const char *), int quiet, const char *wanted)
{
    char original[1100];
    if (!open_db(original, sizeof(original))) return -1;

    uint32_t size = 0;
    if (!ext4_read_start(PACMAN_DB_FILE, &size)) {
        close_db(original);
        return 0;
    }
    if (size > PACMAN_DB_LIMIT) {
        ext4_read_end();
        close_db(original);
        return -1;
    }

    char *data = package_db;
    uint32_t offset = 0;
    while (offset < size) {
        uint32_t block = offset / 1024u;
        uint32_t block_start = block * 1024u;
        uint32_t chunk = size - block_start;
        if (chunk > 1024u) chunk = 1024u;
        uint8_t bytes[1024];
        if (!ext4_read_block(block, bytes)) {
            ext4_read_end();
            close_db(original);
            return -1;
        }
        uint32_t copy = chunk;
        if (copy > size - offset) copy = size - offset;
        for (uint32_t i = 0; i < copy; ++i) data[offset + i] = (char)bytes[i];
        offset += copy;
    }
    ext4_read_end();
    close_db(original);
    data[size] = 0;

    int found = 0;
    uint32_t position = 0;
    while (position < size) {
        char line[160];
        uint32_t used = 0;
        while (position < size && data[position] != '\n' && used + 1 < sizeof(line))
            line[used++] = data[position++];
        while (position < size && data[position] != '\n') position++;
        if (position < size) position++;
        line[used] = 0;
        if (!used || line[0] == '#') continue;

        char *separator = line;
        while (*separator && *separator != ' ') separator++;
        if (!*separator) continue;
        *separator++ = 0;
        while (*separator == ' ') separator++;
        char *version_end = separator;
        while (*version_end && *version_end != ' ') version_end++;
        *version_end = 0;
        if (wanted) {
            if (name_equal(line, wanted)) {
                write(line);
                if (!quiet && *separator) { write(" "); write(separator); }
                write("\n");
                found = 1;
                break;
            }
        } else {
            write(line);
            if (!quiet && *separator) { write(" "); write(separator); }
            write("\n");
            found = 1;
        }
    }
    return found;
}

/* ---- Queries over the local database and the per-package files ---------- */

typedef struct {
    char name[64];
    char version[96];
    char file[64];
} db_entry_t;

static size_t text_length(const char *text)
{
    size_t n = 0;
    while (text[n]) ++n;
    return n;
}

static int copy_field(const char *from, uint32_t length, char *to, size_t capacity)
{
    if (!length || length >= capacity) return 0;
    for (uint32_t i = 0; i < length; ++i) to[i] = from[i];
    to[length] = 0;
    return 1;
}

/* Parses "name version file" (file may be missing in very old records). */
static int db_parse_line(const char *line, uint32_t length, db_entry_t *entry)
{
    uint32_t a = 0;
    while (a < length && line[a] != ' ') ++a;
    if (!copy_field(line, a, entry->name, sizeof(entry->name)) || line[0] == '#') return 0;
    if (a >= length) return 0;
    uint32_t b = a + 1;
    while (b < length && line[b] != ' ') ++b;
    if (!copy_field(line + a + 1, b - a - 1, entry->version, sizeof(entry->version))) return 0;
    entry->file[0] = 0;
    if (b < length && !copy_field(line + b + 1, length - b - 1, entry->file, sizeof(entry->file)))
        return 0;
    return 1;
}

typedef int (*db_visit_fn)(const db_entry_t *entry, void *context);

/* Calls visit for each record; visit returns 0 to stop. Returns 1, or -1 on error. */
static int db_for_each(db_visit_fn visit, void *context)
{
    char original[1100];
    if (!open_db(original, sizeof(original))) return -1;
    uint32_t size = 0;
    int read_result = read_current_file(PACMAN_DB_FILE, (uint8_t *)package_db,
                                        PACMAN_DB_LIMIT, &size);
    close_db(original);
    if (read_result < 0) return -1;
    if (!read_result) return 1;
    for (uint32_t at = 0; at < size;) {
        uint32_t end = at;
        while (end < size && package_db[end] != '\n') ++end;
        db_entry_t entry;
        if (db_parse_line(package_db + at, end - at, &entry) && !visit(&entry, context)) break;
        at = end + 1;
    }
    return 1;
}

typedef struct {
    const char *wanted;
    db_entry_t found;
    int hit;
} db_find_t;

static int db_find_visit(const db_entry_t *entry, void *context)
{
    db_find_t *find = context;
    if (!name_equal(entry->name, find->wanted)) return 1;
    find->found = *entry;
    find->hit = 1;
    return 0;
}

static int db_find(const char *name, db_entry_t *entry)
{
    db_find_t find = {0};
    find.wanted = name;
    if (db_for_each(db_find_visit, &find) < 0) return -1;
    if (find.hit) *entry = find.found;
    return find.hit;
}

int pacman_installed_version(const char *name, char *version, size_t capacity)
{
    if (!valid_component(name)) return -1;
    db_entry_t entry;
    int found = db_find(name, &entry);
    if (found != 1) return found;
    size_t n = text_length(entry.version);
    if (n >= capacity) return -1;
    for (size_t i = 0; i <= n; ++i) version[i] = entry.version[i];
    return 1;
}

typedef struct {
    pacman_package_t *packages;
    size_t capacity, count;
} arch_list_t;

static int arch_list_visit(const db_entry_t *entry, void *context)
{
    arch_list_t *list = context;
    if (!name_equal(entry->file, "@arch")) return 1;
    if (list->count < list->capacity) {
        pacman_package_t *out = &list->packages[list->count];
        for (size_t i = 0; i <= text_length(entry->name); ++i) out->name[i] = entry->name[i];
        for (size_t i = 0; i <= text_length(entry->version); ++i) out->version[i] = entry->version[i];
    }
    ++list->count;
    return 1;
}

int pacman_arch_packages(pacman_package_t *packages, size_t capacity)
{
    arch_list_t list = { packages, capacity, 0 };
    if (db_for_each(arch_list_visit, &list) < 0) return -1;
    return (int)list.count;
}

int pacman_unregister(const char *package_name)
{
    if (!valid_component(package_name)) return -1;
    char original[1100];
    if (!open_db(original, sizeof(original))) return -1;
    uint32_t size = 0;
    int read_result = read_current_file(PACMAN_DB_FILE, (uint8_t *)package_db,
                                        PACMAN_DB_LIMIT, &size);
    if (read_result != 1) { close_db(original); return read_result < 0 ? -1 : 0; }
    uint32_t output = 0;
    int found = 0;
    for (uint32_t at = 0; at < size;) {
        uint32_t end = at;
        while (end < size && package_db[end] != '\n') ++end;
        uint32_t next = end < size ? end + 1 : end;
        db_entry_t entry;
        if (db_parse_line(package_db + at, end - at, &entry) && name_equal(entry.name, package_name))
            found = 1;
        else
            for (uint32_t i = at; i < next; ++i) package_file[output++] = (uint8_t)package_db[i];
        at = next;
    }
    int ok = !found || ext4_write(PACMAN_DB_FILE, package_file, output);
    close_db(original);
    return ok ? found : -1;
}

/* ---- Version comparison (libalpm's rpmvercmp / alpm_pkg_vercmp) --------- */

static int is_digit(char c) { return c >= '0' && c <= '9'; }
static int is_alpha(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
static int is_alnum(char c) { return is_digit(c) || is_alpha(c); }

static int segment_compare(const char *a, size_t a_length, const char *b, size_t b_length)
{
    size_t n = a_length < b_length ? a_length : b_length;
    for (size_t i = 0; i < n; ++i)
        if (a[i] != b[i]) return (unsigned char)a[i] < (unsigned char)b[i] ? -1 : 1;
    if (a_length == b_length) return 0;
    return a_length < b_length ? -1 : 1;
}

static int rpmvercmp(const char *a, size_t a_length, const char *b, size_t b_length)
{
    if (!segment_compare(a, a_length, b, b_length)) return 0;
    size_t one = 0, two = 0;
    while (one < a_length && two < b_length) {
        size_t sep1 = one, sep2 = two;
        while (one < a_length && !is_alnum(a[one])) ++one;
        while (two < b_length && !is_alnum(b[two])) ++two;
        if (one == a_length || two == b_length) break;
        if (one - sep1 != two - sep2) return one - sep1 < two - sep2 ? -1 : 1;
        size_t end1 = one, end2 = two;
        int numeric = is_digit(a[one]);
        if (numeric) {
            while (end1 < a_length && is_digit(a[end1])) ++end1;
            while (end2 < b_length && is_digit(b[end2])) ++end2;
        } else {
            while (end1 < a_length && is_alpha(a[end1])) ++end1;
            while (end2 < b_length && is_alpha(b[end2])) ++end2;
        }
        /* Segments of different kinds: a number is newer than letters. */
        if (end2 == two) return numeric ? 1 : -1;
        if (numeric) {
            while (one < end1 && a[one] == '0') ++one;
            while (two < end2 && b[two] == '0') ++two;
            if (end1 - one != end2 - two) return end1 - one > end2 - two ? 1 : -1;
        }
        int result = segment_compare(a + one, end1 - one, b + two, end2 - two);
        if (result) return result;
        one = end1;
        two = end2;
    }
    if (one == a_length && two == b_length) return 0;
    /* A remaining letter segment never beats an empty string ("1.0a" < "1.0"). */
    if ((one == a_length && !is_alpha(b[two])) || (one < a_length && is_alpha(a[one]))) return -1;
    return 1;
}

typedef struct {
    const char *epoch, *version, *release;
    size_t epoch_length, version_length, release_length;
} evr_t;

static void parse_evr(const char *text, evr_t *evr)
{
    size_t n = text_length(text), at = 0;
    while (at < n && is_digit(text[at])) ++at;
    if (at < n && text[at] == ':') {
        evr->epoch = text; evr->epoch_length = at ? at : 1;
        if (!at) evr->epoch = "0";
        text += at + 1; n -= at + 1;
    } else {
        evr->epoch = "0"; evr->epoch_length = 1;
    }
    size_t dash = n;
    for (size_t i = 0; i < n; ++i) if (text[i] == '-') dash = i;
    evr->version = text; evr->version_length = dash;
    evr->release = dash < n ? text + dash + 1 : 0;
    evr->release_length = dash < n ? n - dash - 1 : 0;
}

int pacman_vercmp(const char *left, const char *right)
{
    if (name_equal(left, right)) return 0;
    evr_t a, b;
    parse_evr(left, &a);
    parse_evr(right, &b);
    int result = rpmvercmp(a.epoch, a.epoch_length, b.epoch, b.epoch_length);
    if (!result) result = rpmvercmp(a.version, a.version_length, b.version, b.version_length);
    if (!result && a.release && b.release)
        result = rpmvercmp(a.release, a.release_length, b.release, b.release_length);
    return result;
}

/* ---- Per-package files in /var/lib/pacman ------------------------------ */

typedef int (*line_visit_fn)(const char *line, void *context);

/* Streams NAME+suffix line by line (the cwd must be /var/lib/pacman).
 * Returns 1 when read, 0 when absent and -1 on error. */
static int for_each_line(const char *name, const char *suffix, line_visit_fn visit, void *context)
{
    char filename[80];
    size_t n = 0, s = 0;
    while (name[n] && n < 63) { filename[n] = name[n]; ++n; }
    while (suffix[s] && n + 1 < sizeof(filename)) filename[n++] = suffix[s++];
    filename[n] = 0;
    uint32_t size = 0;
    if (!ext4_read_start(filename, &size)) return ext4_entry_exists(filename) == 0 ? 0 : -1;
    char line[320];
    size_t used = 0;
    int stop = 0;
    for (uint32_t offset = 0; offset < size && !stop; offset += 1024u) {
        uint8_t block[1024];
        if (!ext4_read_block(offset / 1024u, block)) { ext4_read_end(); return -1; }
        uint32_t count = size - offset > 1024u ? 1024u : size - offset;
        for (uint32_t i = 0; i < count && !stop; ++i) {
            if (block[i] != '\n') {
                if (used + 1 < sizeof(line)) line[used++] = (char)block[i];
                continue;
            }
            line[used] = 0;
            if (used && !visit(line, context)) stop = 1;
            used = 0;
        }
    }
    if (!stop && used) { line[used] = 0; (void)visit(line, context); }
    ext4_read_end();
    return 1;
}

typedef struct {
    pacman_write_fn write;
    unsigned count;
} file_list_t;

static int file_list_visit(const char *line, void *context)
{
    file_list_t *list = context;
    if (line[0] == 0 || line[1] != ' ') return 1;
    ++list->count;
    if (list->write) {
        list->write("/");
        list->write(line + 2);
        if (line[0] == 'd') list->write("/");
        list->write("\n");
    }
    return 1;
}

int pacman_list_files(const char *name, pacman_write_fn write)
{
    db_entry_t entry;
    int found = db_find(name, &entry);
    if (found != 1) return found;
    if (!name_equal(entry.file, "@arch")) {
        write("/apps/"); write(entry.file); write("\n");
        return 1;
    }
    char original[1100];
    if (!open_db(original, sizeof(original))) return -1;
    file_list_t list = { write, 0 };
    int result = for_each_line(name, ".files", file_list_visit, &list);
    close_db(original);
    return result < 0 ? -1 : 1;
}

typedef struct {
    void (*visit)(const char *path, void *context);
    void *context;
} visit_files_t;

static int visit_files_line(const char *line, void *context)
{
    const visit_files_t *files = context;
    if (!line[0] || line[1] != ' ') return 1;
    char path[320];
    size_t n = 0;
    while (line[2 + n] && n + 2 < sizeof(path)) { path[n] = line[2 + n]; ++n; }
    if (line[0] == 'd') path[n++] = '/';
    path[n] = 0;
    files->visit(path, files->context);
    return 1;
}

int pacman_visit_files(const char *name, void (*visit)(const char *path, void *context), void *context)
{
    char original[1100];
    visit_files_t files = { visit, context };
    if (!valid_component(name) || !open_db(original, sizeof(original))) return -1;
    int result = for_each_line(name, ".files", visit_files_line, &files);
    close_db(original);
    return result;
}

/* Lexically turns PATH into "a/b/c" relative to /, using the current directory. */
static int normalize_path(const char *path, char *output, size_t capacity)
{
    char joined[1200];
    size_t used = 0;
    if (path[0] != '/') {
        if (!ext4_pwd(joined, sizeof(joined))) return 0;
        used = text_length(joined);
        if (used + 1 >= sizeof(joined)) return 0;
        joined[used++] = '/';
    }
    for (size_t i = 0; path[i]; ++i) {
        if (used + 1 >= sizeof(joined)) return 0;
        joined[used++] = path[i];
    }
    joined[used] = 0;
    size_t out = 0;
    for (size_t at = 0; at < used;) {
        while (at < used && joined[at] == '/') ++at;
        size_t start = at;
        while (at < used && joined[at] != '/') ++at;
        size_t length = at - start;
        if (!length || (length == 1 && joined[start] == '.')) continue;
        if (length == 2 && joined[start] == '.' && joined[start + 1] == '.') {
            while (out && output[out - 1] != '/') --out;
            if (out) --out;
            continue;
        }
        if (out + length + 2 >= capacity) return 0;
        if (out) output[out++] = '/';
        for (size_t i = 0; i < length; ++i) output[out++] = joined[start + i];
    }
    output[out] = 0;
    return out != 0;
}

typedef struct {
    const char *path;
    int hit;
} owner_search_t;

static int owner_line_visit(const char *line, void *context)
{
    owner_search_t *search = context;
    if (line[0] == 0 || line[1] != ' ' || !name_equal(line + 2, search->path)) return 1;
    search->hit = 1;
    return 0;
}

typedef struct {
    const char *path;
    pacman_write_fn write;
    int found, failed;
} owner_t;

static int owner_visit(const db_entry_t *entry, void *context)
{
    owner_t *owner = context;
    int hit = 0;
    if (name_equal(entry->file, "@arch")) {
        owner_search_t search = { owner->path, 0 };
        if (for_each_line(entry->name, ".files", owner_line_visit, &search) < 0) owner->failed = 1;
        hit = search.hit;
    } else if (entry->file[0]) {
        const char *apps = "apps/";
        size_t i = 0;
        while (apps[i] && owner->path[i] == apps[i]) ++i;
        hit = !apps[i] && name_equal(owner->path + i, entry->file);
    }
    if (hit) {
        owner->write("/"); owner->write(owner->path); owner->write(" pertence a ");
        owner->write(entry->name); owner->write(" "); owner->write(entry->version);
        owner->write("\n");
        owner->found = 1;
    }
    return 1;
}

int pacman_owner(const char *path, pacman_write_fn write)
{
    char normalized[320];
    if (!normalize_path(path, normalized, sizeof(normalized))) return -1;
    owner_t owner = { normalized, write, 0, 0 };
    /* Read the whole database first: the manifests are streamed from the same
     * directory (/var/lib/pacman) while the records are visited. */
    char original[1100];
    if (!open_db(original, sizeof(original))) return -1;
    uint32_t size = 0;
    int result = read_current_file(PACMAN_DB_FILE, (uint8_t *)package_db, PACMAN_DB_LIMIT, &size);
    for (uint32_t at = 0; result == 1 && at < size;) {
        uint32_t end = at;
        while (end < size && package_db[end] != '\n') ++end;
        db_entry_t entry;
        if (db_parse_line(package_db + at, end - at, &entry)) (void)owner_visit(&entry, &owner);
        at = end + 1;
    }
    close_db(original);
    if (result < 0 || owner.failed) return -1;
    return owner.found;
}

typedef struct {
    pacman_write_fn write;
    unsigned count;
} deps_print_t;

static int deps_print_visit(const char *line, void *context)
{
    deps_print_t *print = context;
    if (print->count++) print->write("  ");
    print->write(line);
    return 1;
}

typedef struct {
    const char *wanted;
    int hit;
} deps_search_t;

static int deps_search_visit(const char *line, void *context)
{
    deps_search_t *search = context;
    if (!name_equal(line, search->wanted)) return 1;
    search->hit = 1;
    return 0;
}

/* Fills required_by with the installed Arch packages whose .deps name NAME. */
int pacman_required_by(const char *name, pacman_package_t *required_by, size_t capacity)
{
    static pacman_package_t packages[PACMAN_PACKAGE_LIMIT];
    int count = pacman_arch_packages(packages, PACMAN_PACKAGE_LIMIT);
    if (count < 0) return -1;
    if ((size_t)count > PACMAN_PACKAGE_LIMIT) count = PACMAN_PACKAGE_LIMIT;
    char original[1100];
    if (!open_db(original, sizeof(original))) return -1;
    size_t found = 0;
    int result = 0;
    for (int i = 0; i < count; ++i) {
        if (name_equal(packages[i].name, name)) continue;
        deps_search_t search = { name, 0 };
        if (for_each_line(packages[i].name, ".deps", deps_search_visit, &search) < 0) { result = -1; break; }
        if (!search.hit) continue;
        if (found < capacity) required_by[found] = packages[i];
        ++found;
    }
    close_db(original);
    return result < 0 ? -1 : (int)found;
}

/* Installed Arch package whose NAME.provides lists `name` (a virtual
 * dependency such as ruby-reline, provided by ruby). 1 = found (its name goes
 * to provider), 0 = none, -1 = database error. */
int pacman_provider(const char *name, char *provider, size_t capacity)
{
    static pacman_package_t packages[PACMAN_PACKAGE_LIMIT];
    int count = pacman_arch_packages(packages, PACMAN_PACKAGE_LIMIT);
    if (count < 0) return -1;
    if ((size_t)count > PACMAN_PACKAGE_LIMIT) count = PACMAN_PACKAGE_LIMIT;
    char original[1100];
    if (!open_db(original, sizeof(original))) return -1;
    int result = 0;
    for (int i = 0; i < count && result == 0; ++i) {
        deps_search_t search = { name, 0 };
        if (for_each_line(packages[i].name, ".provides", deps_search_visit, &search) < 0) result = -1;
        else if (search.hit) {
            size_t n = 0;
            while (packages[i].name[n] && n + 1 < capacity) { provider[n] = packages[i].name[n]; ++n; }
            if (capacity) provider[n] = 0;
            result = 1;
        }
    }
    close_db(original);
    return result;
}

/* Was NAME.provides recorded (at install, or later by the resolver)? */
int pacman_provides_recorded(const char *package)
{
    if (!valid_component(package)) return 0;
    char filename[80], original[1100];
    size_t n = 0;
    while (package[n] && n < 63) { filename[n] = package[n]; ++n; }
    static const char suffix[] = ".provides";
    for (size_t i = 0; i < sizeof(suffix); ++i) filename[n + i] = suffix[i];
    if (!open_db(original, sizeof(original))) return 0;
    int exists = ext4_entry_exists(filename) == 1;
    close_db(original);
    return exists;
}

/* Records NAME.provides for a package installed before the file existed. */
int pacman_store_provides(const char *package, const char *text, size_t length)
{
    if (!valid_component(package)) return 0;
    char filename[80], original[1100];
    size_t n = 0;
    while (package[n] && n < 63) { filename[n] = package[n]; ++n; }
    static const char suffix[] = ".provides";
    for (size_t i = 0; i < sizeof(suffix); ++i) filename[n + i] = suffix[i];
    if (!open_db(original, sizeof(original))) return 0;
    int ok = ext4_write(filename, (const uint8_t *)text, length);
    close_db(original);
    return ok;
}

int pacman_show_info(const char *name, pacman_write_fn write)
{
    if (!valid_component(name)) return -1;
    db_entry_t entry;
    int found = db_find(name, &entry);
    if (found != 1) return found;
    int arch = name_equal(entry.file, "@arch");
    write("Nome            : "); write(entry.name); write("\n");
    write("Versao          : "); write(entry.version); write("\n");
    write("Origem          : ");
    if (arch) write("repositorio Arch ou pacote .pkg.tar local\n");
    else { write("pacote maiOS (/apps/"); write(entry.file); write(")\n"); }
    if (!arch) return 1;

    char original[1100];
    if (!open_db(original, sizeof(original))) return -1;
    write("Depende de      : ");
    deps_print_t deps = { write, 0 };
    int deps_result = for_each_line(name, ".deps", deps_print_visit, &deps);
    if (deps_result == 0) write("(desconhecido)");
    else if (deps_result < 0) write("(erro de leitura)");
    else if (!deps.count) write("Nada");
    write("\n");
    file_list_t files = { 0, 0 };
    int files_result = for_each_line(name, ".files", file_list_visit, &files);
    close_db(original);

    static pacman_package_t required_by[32];
    int required = pacman_required_by(name, required_by, 32);
    write("Exigido por     : ");
    if (required < 0) write("(erro de leitura)");
    else if (!required) write("Nada");
    for (int i = 0; i < required && i < 32; ++i) {
        if (i) write("  ");
        write(required_by[i].name);
    }
    if (required > 32) write("  ...");
    write("\n");
    write("Arquivos        : ");
    if (files_result == 1) {
        char digits[12];
        size_t n = 0;
        unsigned value = files.count;
        do { digits[n++] = (char)('0' + value % 10u); value /= 10u; } while (value);
        char text[12];
        for (size_t i = 0; i < n; ++i) text[i] = digits[n - 1 - i];
        text[n] = 0;
        write(text);
    } else write("(sem manifesto)");
    write("\n");
    return 1;
}

/* ---- Package cache ------------------------------------------------------ */

static int starts_with_text(const char *text, const char *prefix)
{
    while (*prefix && *text == *prefix) { ++text; ++prefix; }
    return *prefix == 0;
}

/* Does FILENAME ("name-ver-rel-arch.pkg.tar.zst") hold an installed version? */
static int cached_file_installed(const char *filename, const pacman_package_t *packages, int count)
{
    for (int i = 0; i < count; ++i) {
        char prefix[170];
        size_t n = 0;
        for (size_t j = 0; packages[i].name[j]; ++j) prefix[n++] = packages[i].name[j];
        prefix[n++] = '-';
        for (size_t j = 0; packages[i].version[j]; ++j) prefix[n++] = packages[i].version[j];
        prefix[n++] = '-';
        prefix[n] = 0;
        if (!starts_with_text(filename, prefix)) continue;
        const char *rest = filename + n;
        if (name_equal(rest, "x86_64.pkg.tar.zst") || name_equal(rest, "any.pkg.tar.zst")) return 1;
    }
    return 0;
}

int pacman_clean_cache(int remove_all, unsigned *kept)
{
    static pacman_package_t packages[PACMAN_PACKAGE_LIMIT];
    static ext4_entry_t entries[512];
    int count = 0;
    *kept = 0;
    if (!remove_all) {
        count = pacman_arch_packages(packages, PACMAN_PACKAGE_LIMIT);
        if (count < 0) return -1;
        if (count > PACMAN_PACKAGE_LIMIT) count = PACMAN_PACKAGE_LIMIT;
    }
    char original[1100];
    if (!ext4_pwd(original, sizeof(original))) return -1;
    if (!ext4_chdir("/var/cache/pacman/pkg")) { (void)ext4_chdir(original); return 0; }
    int listed = ext4_list(entries, sizeof(entries) / sizeof(entries[0]));
    if (listed < 0) { (void)ext4_chdir(original); return -1; }
    if ((size_t)listed > sizeof(entries) / sizeof(entries[0]))
        listed = (int)(sizeof(entries) / sizeof(entries[0]));
    int removed = 0;
    for (int i = 0; i < listed; ++i) {
        if (entries[i].directory) continue;
        if (!remove_all && cached_file_installed(entries[i].name, packages, count)) { ++*kept; continue; }
        if (ext4_unlink(entries[i].name)) ++removed;
    }
    (void)ext4_chdir(original);
    return removed;
}
