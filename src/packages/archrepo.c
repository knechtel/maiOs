#include <stddef.h>
#include <stdint.h>
#include "archrepo.h"
#include "ext4.h"
#include "net.h"
#include "pacman.h"
#include "syncdb.h"
#include "transaction.h"

#define JSON_CAPACITY 65536u

extern void maios_busy_pump(void);
#define PACKAGE_CAPACITY (64u * 1024u * 1024u)
/* O gcc puxa uns 60 pacotes (binutils, curl, coreutils, pam, krb5...). */
#define PACKAGE_LIMIT 256u
#define DEPENDENCY_LIMIT 64u
#define SYNC_ARCHIVE_CAPACITY (24u * 1024u * 1024u) /* extra.db tem uns 9 MB */
#define SYNC_INDEX_CAPACITY (1024u * 1024u)          /* o índice do extra, uns 280 KB */

typedef struct {
    char data[JSON_CAPACITY];
    size_t length;
} json_response_t;

typedef struct {
    uint8_t block[1024];
    uint16_t used;
    uint32_t block_index, total;
    int failed;
} package_writer_t;

typedef struct {
    char filename[128];
    char repository[16];
    char version[112];
    uint32_t compressed_size;
    char dependencies[DEPENDENCY_LIMIT][64];
    size_t dependency_count;
} package_metadata_t;

static json_response_t response;
static char requested_packages[PACKAGE_LIMIT][64];
static size_t requested_count;
static archrepo_log_fn report;
static int last_error;

int archrepo_last_error(void) { return last_error; }

static void set_error(int error)
{
    if (last_error == ARCHREPO_ERROR_NONE) last_error = error;
}

static int same_text(const char *a, const char *b)
{
    while (*a && *b && *a == *b) { ++a; ++b; }
    return *a == 0 && *b == 0;
}

static int safe_component(const char *text)
{
    size_t n = 0;
    if (!text || !*text) return 0;
    while (text[n]) {
        char c = text[n++];
        if (n > 63 || !((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '+')) return 0;
    }
    return 1;
}

static int safe_archive_filename(const char *text)
{
    size_t n = 0;
    if (!text || !*text) return 0;
    while (text[n]) {
        char c = text[n++];
        if (n > 127 || !((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '+' || c == ':')) return 0;
    }
    return 1;
}

static int json_sink(const uint8_t *data, uint16_t length, void *context)
{
    json_response_t *response = context;
    maios_busy_pump();
    if (length > sizeof(response->data) - 1 - response->length) return 0;
    for (uint16_t i = 0; i < length; ++i) response->data[response->length++] = (char)data[i];
    response->data[response->length] = 0;
    return 1;
}

static int package_sink(const uint8_t *data, uint16_t length, void *context)
{
    package_writer_t *writer = context;
    maios_busy_pump();
    ext4_yield(); /* the download holds the cache file's write stream */
    if (writer->total > PACKAGE_CAPACITY - length) { writer->failed = 1; return 0; }
    for (uint16_t i = 0; i < length; ++i) {
        writer->block[writer->used++] = data[i];
        if (writer->used == sizeof(writer->block)) {
            if (!ext4_write_block(writer->block_index++, writer->block, sizeof(writer->block))) {
                writer->failed = 1; return 0;
            }
            writer->used = 0;
        }
    }
    writer->total += length;
    return 1;
}

static int package_finish(package_writer_t *writer)
{
    if (writer->used && !writer->failed) {
        if (!ext4_write_block(writer->block_index, writer->block, writer->used)) writer->failed = 1;
    }
    int saved = ext4_write_finish(writer->total);
    return !writer->failed && saved;
}

static const char *json_key(const char *json, const char *key)
{
    size_t key_length = 0;
    while (key[key_length]) ++key_length;
    const char *p = json;
    while (*p) {
        if (*p++ != '"') continue;
        const char *start = p;
        int escaped = 0;
        while (*p) {
            if (!escaped && *p == '"') break;
            if (!escaped && *p == '\\') escaped = 1;
            else escaped = 0;
            ++p;
        }
        if (!*p) return 0;
        const char *end = p++;
        if (!escaped && (size_t)(end - start) == key_length) {
            size_t i = 0;
            while (i < key_length && start[i] == key[i]) ++i;
            if (i == key_length) {
                while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
                if (*p++ != ':') continue;
                while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
                return p;
            }
        }
    }
    return 0;
}

static int json_string(const char *value, char *output, size_t capacity)
{
    size_t used = 0;
    if (!value || *value++ != '"') return 0;
    while (*value && *value != '"') {
        char c = *value++;
        if (c == '\\') {
            c = *value++;
            if (!c) return 0;
            if (c == '"' || c == '\\' || c == '/') { }
            else if (c == 'b') c = '\b';
            else if (c == 'f') c = '\f';
            else if (c == 'n') c = '\n';
            else if (c == 'r') c = '\r';
            else if (c == 't') c = '\t';
            else return 0;
        }
        if (used + 1 >= capacity) return 0;
        output[used++] = c;
    }
    if (*value != '"') return 0;
    output[used] = 0;
    return 1;
}

static int copy_dependency_name(const char *value, char *name, size_t capacity)
{
    size_t n = 0;
    while (value[n] && value[n] != '>' && value[n] != '<' && value[n] != '=' && value[n] != ':') ++n;
    if (!n || n >= capacity) return 0;
    for (size_t i = 0; i < n; ++i) name[i] = value[i];
    name[n] = 0;
    /* Sonames ("libisl.so") are virtual names: install_one finds the package
     * that provides them in the repository index (sync_provider). */
    /* Arch's bash package provides the virtual dependency named "sh". */
    if (same_text(name, "sh")) {
        name[0] = 'b'; name[1] = 'a'; name[2] = 's'; name[3] = 'h'; name[4] = 0;
    }
    return safe_component(name);
}

static int json_u32(const char *value, uint32_t *out)
{
    if (!value || *value < '0' || *value > '9') return 0;
    uint32_t result = 0;
    while (*value >= '0' && *value <= '9') {
        uint32_t digit = (uint32_t)(*value++ - '0');
        if (result > (UINT32_MAX - digit) / 10u) return 0;
        result = result * 10u + digit;
    }
    *out = result;
    return 1;
}

static size_t append(char *output, size_t used, size_t capacity, const char *text)
{
    while (*text && used + 1 < capacity) output[used++] = *text++;
    output[used < capacity ? used : capacity - 1] = 0;
    return *text ? capacity : used;
}

/* "[epoch:]pkgver-pkgrel" from the package JSON, as .PKGINFO writes it. */
static int json_full_version(const char *json, char *version, size_t capacity)
{
    char pkgver[96], pkgrel[16], epoch_text[12];
    uint32_t epoch = 0;
    if (!json_string(json_key(json, "pkgver"), pkgver, sizeof(pkgver)) ||
        !json_string(json_key(json, "pkgrel"), pkgrel, sizeof(pkgrel))) return 0;
    const char *epoch_field = json_key(json, "epoch");
    if (epoch_field && !json_u32(epoch_field, &epoch)) epoch = 0;
    size_t used = 0;
    version[0] = 0;
    if (epoch) {
        size_t n = 0;
        char digits[12];
        do { digits[n++] = (char)('0' + epoch % 10u); epoch /= 10u; } while (epoch);
        for (size_t i = 0; i < n; ++i) epoch_text[i] = digits[n - 1 - i];
        epoch_text[n] = 0;
        used = append(version, used, capacity, epoch_text);
        used = append(version, used, capacity, ":");
    }
    used = append(version, used, capacity, pkgver);
    used = append(version, used, capacity, "-");
    used = append(version, used, capacity, pkgrel);
    return used < capacity;
}

/* Fetches /packages/REPO/ARCH/NAME/json/ into response; returns the repository or 0. */
static const char *fetch_package_json(const char *name)
{
    static const char *const repositories[] = {"core", "extra"};
    static const char *const architectures[] = {"x86_64", "any"};
    char path[256];
    for (size_t r = 0; r < sizeof(repositories) / sizeof(repositories[0]); ++r) {
        for (size_t a = 0; a < sizeof(architectures) / sizeof(architectures[0]); ++a) {
            size_t n = 0;
            const char *parts[] = {"/packages/", repositories[r], "/", architectures[a], "/", name, "/json/"};
            for (size_t p = 0; p < sizeof(parts) / sizeof(parts[0]); ++p)
                n = append(path, n, sizeof(path), parts[p]);
            if (n >= sizeof(path)) return 0;
            uint16_t status = 0;
            uint32_t length = 0;
            response.length = 0; response.data[0] = 0;
            if (net_https_request("archlinux.org", path, "GET", 0, 0, 0,
                                  json_sink, &response, &length, &status) && status == 200)
                return repositories[r];
        }
    }
    return 0;
}

static int fetch_metadata(const char *name, package_metadata_t *metadata)
{
    metadata->dependency_count = 0;
    metadata->compressed_size = 0;
    const char *repository = fetch_package_json(name);
    if (!repository) return 0;
    if (!json_string(json_key(response.data, "filename"), metadata->filename,
                     sizeof(metadata->filename)) || !safe_archive_filename(metadata->filename)) return 0;
    size_t fl = 0; while (metadata->filename[fl]) ++fl;
    if (fl < 12 || !same_text(metadata->filename + fl - 12, ".pkg.tar.zst")) return 0;
    size_t rl = 0; while (repository[rl]) ++rl;
    if (rl + 1 > sizeof(metadata->repository)) return 0;
    for (size_t i = 0; i <= rl; ++i) metadata->repository[i] = repository[i];
    if (!json_full_version(response.data, metadata->version, sizeof(metadata->version))) return 0;
    (void)json_u32(json_key(response.data, "compressed_size"), &metadata->compressed_size);
    const char *array = json_key(response.data, "depends");
    if (array && *array == '[') {
        ++array;
        while (*array && *array != ']' && metadata->dependency_count < DEPENDENCY_LIMIT) {
            while (*array == ' ' || *array == '\t' || *array == '\r' || *array == '\n' || *array == ',') ++array;
            if (*array == ']') break;
            char item[128], dependency[64];
            if (!json_string(array, item, sizeof(item))) break;
            if (copy_dependency_name(item, dependency, sizeof(dependency))) {
                size_t i = 0;
                while (dependency[i]) { metadata->dependencies[metadata->dependency_count][i] = dependency[i]; ++i; }
                metadata->dependencies[metadata->dependency_count][i] = 0;
                ++metadata->dependency_count;
            }
            while (*array && *array != '"') ++array;
            if (*array) ++array;
            while (*array && *array != ',' && *array != ']') ++array;
        }
    }
    return 1;
}

static int ensure_cache_directory(void)
{
    static const char *const components[] = {"/", "var", "cache", "pacman", "pkg"};
    if (!ext4_chdir("/")) return 0;
    for (size_t i = 1; i < sizeof(components) / sizeof(components[0]); ++i) {
        if (!ext4_chdir(components[i]) && (!ext4_mkdir(components[i]) || !ext4_chdir(components[i]))) return 0;
    }
    return 1;
}

/* Downloads the archive into /var/cache/pacman/pkg, checking the size the
 * repository announced. */
static int download_package(const package_metadata_t *metadata)
{
    char previous[256], request_path[256];
    if (!ext4_pwd(previous, sizeof(previous))) { set_error(ARCHREPO_ERROR_CACHE); return 0; }
    if (!ensure_cache_directory()) { (void)ext4_chdir(previous); set_error(ARCHREPO_ERROR_CACHE); return 0; }
    const char *filename = metadata->filename;
    uint32_t cached_size = 0;
    if (metadata->compressed_size && ext4_read_start(filename, &cached_size)) {
        ext4_read_end();
        if (cached_size == metadata->compressed_size) { (void)ext4_chdir(previous); return 1; }
    }
    static const char *const mirror_hosts[] = {"geo.mirror.pkgbuild.com", "mirrors.kernel.org"};
    static const char *const mirror_prefixes[] = {"/", "/archlinux/"};
    int package_ready = 0;
    for (size_t mirror = 0; mirror < sizeof(mirror_hosts) / sizeof(mirror_hosts[0]) && !package_ready; ++mirror) {
        size_t n = append(request_path, 0, sizeof(request_path), mirror_prefixes[mirror]);
        n = append(request_path, n, sizeof(request_path), metadata->repository);
        n = append(request_path, n, sizeof(request_path), "/os/x86_64/");
        n = append(request_path, n, sizeof(request_path), filename);
        if (n >= sizeof(request_path)) {
            (void)ext4_chdir(previous); set_error(ARCHREPO_ERROR_DOWNLOAD); return 0;
        }
        for (uint8_t attempt = 0; attempt < 2 && !package_ready; ++attempt) {
            package_writer_t writer = {0};
            if (!ext4_write_begin(filename)) {
                (void)ext4_chdir(previous); set_error(ARCHREPO_ERROR_CACHE); return 0;
            }
            uint16_t status = 0; uint32_t received = 0;
            int downloaded = net_https_request(mirror_hosts[mirror], request_path, "GET", 0, 0, 0,
                                               package_sink, &writer, &received, &status);
            int saved = package_finish(&writer);
            package_ready = downloaded && status == 200 && saved &&
                            writer.total != 0 && received == writer.total &&
                            (!metadata->compressed_size || writer.total == metadata->compressed_size);
            if (!package_ready) {
                int removed = ext4_unlink(filename);
                if (!saved || !removed) {
                    (void)ext4_chdir(previous);
                    set_error(ARCHREPO_ERROR_CACHE);
                    return 0;
                }
            }
        }
    }
    (void)ext4_chdir(previous);
    if (!package_ready) set_error(ARCHREPO_ERROR_DOWNLOAD);
    return package_ready;
}

/* Põe na transação o arquivo já baixado. */
static int queue_package(const package_metadata_t *metadata, const char *name, int replace)
{
    char archive_path[256];
    size_t n = append(archive_path, 0, sizeof(archive_path), "/var/cache/pacman/pkg/");
    n = append(archive_path, n, sizeof(archive_path), metadata->filename);
    if (n >= sizeof(archive_path)) { set_error(ARCHREPO_ERROR_CACHE); return 0; }
    if (transaction_install(name, archive_path, replace)) return 1;
    set_error(ARCHREPO_ERROR_DEPENDENCY);
    return 0;
}

static int remember_request(const char *name)
{
    for (size_t i = 0; i < requested_count; ++i)
        if (same_text(requested_packages[i], name)) return 0;
    if (requested_count == PACKAGE_LIMIT) { set_error(ARCHREPO_ERROR_DEPENDENCY); return -1; }
    size_t name_length = 0; while (name[name_length]) ++name_length;
    for (size_t i = 0; i <= name_length; ++i) requested_packages[requested_count][i] = name[i];
    ++requested_count;
    return 1;
}

/* O que os pacotes já resolvidos nesta transação fornecem: eles ainda não estão
 * na base local. Nomes separados por zeros. */
static char pending_provides[65536];
static size_t pending_provides_size;

static int pending_provider(const char *name)
{
    for (size_t at = 0; at < pending_provides_size;) {
        if (same_text(pending_provides + at, name)) return 1;
        while (pending_provides[at]) ++at;
        ++at;
    }
    return 0;
}

/* Guarda a lista "provides" da ficha em response. */
static void remember_provides(void)
{
    const char *array = json_key(response.data, "provides");
    if (!array || *array != '[') return;
    ++array;
    for (;;) {
        while (*array == ' ' || *array == ',' || *array == '\n') ++array;
        char item[128], provided[64];
        if (*array != '"' || !json_string(array, item, sizeof(item))) return;
        ++array;
        while (*array && *array != '"') { if (*array == '\\' && array[1]) ++array; ++array; }
        if (*array == '"') ++array;
        if (!copy_dependency_name(item, provided, sizeof(provided))) continue;
        size_t length = 0;
        while (provided[length]) ++length;
        if (length + 1 > sizeof(pending_provides) - pending_provides_size) return;
        for (size_t i = 0; i <= length; ++i) pending_provides[pending_provides_size++] = provided[i];
    }
}

/* For packages installed before NAME.provides was recorded: a dependency that
 * is not a repository package may be a virtual name provided by an installed
 * one. Packages whose name prefixes it ("ruby" for "ruby-reline") are asked
 * for their "provides" list, which is then recorded for next time. */
static int legacy_provider(const char *name)
{
    static pacman_package_t packages[PACMAN_PACKAGE_LIMIT];
    int count = pacman_arch_packages(packages, PACMAN_PACKAGE_LIMIT);
    if (count <= 0) return 0;
    if ((size_t)count > PACMAN_PACKAGE_LIMIT) count = PACMAN_PACKAGE_LIMIT;
    for (int p = 0; p < count; ++p) {
        const char *candidate = packages[p].name;
        size_t n = 0;
        while (candidate[n] && candidate[n] == name[n]) ++n;
        if (candidate[n] || name[n] != '-') continue;
        if (pacman_provides_recorded(candidate)) continue;
        if (!fetch_package_json(candidate)) continue;
        const char *array = json_key(response.data, "provides");
        if (!array || *array != '[') continue;
        static char text[4096];
        size_t used = 0;
        int found = 0;
        ++array;
        while (*array && *array != ']') {
            while (*array == ' ' || *array == ',' || *array == '\n') ++array;
            if (*array != '"') break;
            char item[128], provided[64];
            if (!json_string(array, item, sizeof(item))) break;
            ++array;
            while (*array && *array != '"') { if (*array == '\\' && array[1]) ++array; ++array; }
            if (*array == '"') ++array;
            if (!copy_dependency_name(item, provided, sizeof(provided))) continue;
            if (same_text(provided, name)) found = 1;
            size_t length = 0; while (provided[length]) ++length;
            if (used + length + 1 > sizeof(text)) continue;
            for (size_t i = 0; i < length; ++i) text[used++] = provided[i];
            text[used++] = '\n';
        }
        (void)pacman_store_provides(candidate, text, used);
        if (found) return 1;
    }
    return 0;
}

/* Nomes virtuais que nenhum pacote instalado fornece ("libverto-module-base",
 * "libisl.so"): a API JSON do Arch só acha pacotes pelo nome, então, como o
 * pacman de verdade, lemos o banco do repositório (REPO.db) e guardamos o que
 * cada pacote fornece em /var/lib/pacman/sync/REPO.provides, uma linha
 * "VIRTUAL PACOTE" por nome. O índice é refeito no máximo uma vez por boot, e
 * só quando o nome procurado não está no que já existe. */
static const char *const sync_repositories[] = {"core", "extra"};
static uint8_t sync_archive[SYNC_ARCHIVE_CAPACITY];
static char sync_index[SYNC_INDEX_CAPACITY];
static uint8_t sync_rebuilt[2];

typedef struct {
    uint8_t *data;
    size_t length, capacity;
} memory_sink_t;

static int memory_sink(const uint8_t *data, uint16_t length, void *context)
{
    memory_sink_t *sink = context;
    maios_busy_pump();
    if (length > sink->capacity - sink->length) return 0;
    for (uint16_t i = 0; i < length; ++i) sink->data[sink->length++] = data[i];
    return 1;
}

static int enter_sync_directory(void)
{
    if (!ext4_chdir("/var/lib/pacman")) return 0;
    return ext4_chdir("sync") || (ext4_mkdir("sync") && ext4_chdir("sync"));
}

static void sync_filename(const char *repository, char *filename, size_t capacity)
{
    size_t n = append(filename, 0, capacity, repository);
    (void)append(filename, n, capacity, ".provides");
}

static int build_sync_index(size_t repository)
{
    static const char *const hosts[] = {"geo.mirror.pkgbuild.com", "mirrors.kernel.org"};
    static const char *const prefixes[] = {"/", "/archlinux/"};
    const char *name = sync_repositories[repository];
    sync_rebuilt[repository] = 1;
    if (report) {
        char label[64];
        size_t n = append(label, 0, sizeof(label), name);
        (void)append(label, n, sizeof(label), ".db (nomes virtuais)");
        report(label);
    }
    memory_sink_t sink = {sync_archive, 0, sizeof(sync_archive)};
    int downloaded = 0;
    for (size_t mirror = 0; mirror < sizeof(hosts) / sizeof(hosts[0]) && !downloaded; ++mirror) {
        char path[96];
        size_t n = append(path, 0, sizeof(path), prefixes[mirror]);
        n = append(path, n, sizeof(path), name);
        n = append(path, n, sizeof(path), "/os/x86_64/");
        n = append(path, n, sizeof(path), name);
        (void)append(path, n, sizeof(path), ".db");
        uint16_t status = 0;
        uint32_t received = 0;
        sink.length = 0;
        downloaded = net_https_request(hosts[mirror], path, "GET", 0, 0, 0, memory_sink, &sink,
                                       &received, &status) &&
                     status == 200 && sink.length && received == sink.length;
    }
    if (!downloaded) return 0;
    long size = syncdb_provides_index(sync_archive, sink.length, sync_index, sizeof(sync_index));
    if (size < 0) return 0;
    char previous[512], filename[32];
    if (!ext4_pwd(previous, sizeof(previous))) return 0;
    sync_filename(name, filename, sizeof(filename));
    int ok = enter_sync_directory() && ext4_write(filename, (const uint8_t *)sync_index, (size_t)size);
    (void)ext4_chdir(previous);
    return ok;
}

/* 1 e o pacote em provider se o índice do repositório lista o nome; 0 se não. */
static int sync_index_lookup(size_t repository, const char *name, char *provider, size_t capacity)
{
    char previous[512], filename[32];
    if (!ext4_pwd(previous, sizeof(previous))) return 0;
    sync_filename(sync_repositories[repository], filename, sizeof(filename));
    uint32_t size = 0;
    int readable = enter_sync_directory() && ext4_read_start(filename, &size);
    if (readable && size > sizeof(sync_index)) { ext4_read_end(); readable = 0; }
    if (readable) {
        for (uint32_t offset = 0; offset < size; offset += 1024u) {
            uint8_t block[1024];
            if (!ext4_read_block(offset / 1024u, block)) { readable = 0; break; }
            uint32_t count = size - offset < 1024u ? size - offset : 1024u;
            for (uint32_t i = 0; i < count; ++i) sync_index[offset + i] = (char)block[i];
        }
        ext4_read_end();
    }
    (void)ext4_chdir(previous);
    if (!readable) return 0;
    for (uint32_t line = 0; line < size;) {
        uint32_t i = 0;
        while (name[i] && line + i < size && sync_index[line + i] == name[i]) ++i;
        uint32_t end = line;
        while (end < size && sync_index[end] != '\n') ++end;
        if (!name[i] && line + i < size && sync_index[line + i] == ' ') {
            uint32_t start = line + i + 1, n = 0;
            while (start + n < end && n + 1 < capacity) { provider[n] = sync_index[start + n]; ++n; }
            provider[n] = 0;
            if (n) return 1;
        }
        line = end + 1;
    }
    return 0;
}

static int sync_provider(const char *name, char *provider, size_t capacity)
{
    for (int pass = 0; pass < 2; ++pass) {
        for (size_t r = 0; r < sizeof(sync_repositories) / sizeof(sync_repositories[0]); ++r)
            if (sync_index_lookup(r, name, provider, capacity)) return 1;
        if (pass) break;
        int rebuilt = 0;
        for (size_t r = 0; r < sizeof(sync_repositories) / sizeof(sync_repositories[0]); ++r)
            if (!sync_rebuilt[r] && build_sync_index(r)) rebuilt = 1;
        if (!rebuilt) break;
    }
    return 0;
}

static int install_one(const char *name, unsigned depth)
{
    if (!safe_component(name) || depth >= 16) { set_error(ARCHREPO_ERROR_PACKAGE_NAME); return 0; }
    int installed = pacman_package_installed(name);
    if (installed > 0) return 1;
    if (installed < 0) { set_error(ARCHREPO_ERROR_PACKAGE_DATABASE); return 0; }
    char provider[64];
    int provided = pacman_provider(name, provider, sizeof(provider));
    if (provided > 0) return 1;
    if (provided < 0) { set_error(ARCHREPO_ERROR_PACKAGE_DATABASE); return 0; }
    if (pending_provider(name)) return 1;
    int fresh = remember_request(name);
    if (fresh <= 0) return fresh == 0;
    if (report) report(name);

    /* A dependency may be a virtual name that an installed package provides
     * (ruby provides ruby-reline and ruby-cgi). Real pacman prefers it over a
     * repository package of the same name. */
    if (depth > 0 && legacy_provider(name)) return 1;
    package_metadata_t metadata;
    if (!fetch_metadata(name, &metadata)) {
        /* Não é pacote: talvez um nome virtual que algum pacote fornece. */
        char provider[64];
        if (sync_provider(name, provider, sizeof(provider)) && !same_text(provider, name))
            return install_one(provider, depth + 1);
        set_error(ARCHREPO_ERROR_METADATA);
        return 0;
    }
    remember_provides();
    for (size_t i = 0; i < metadata.dependency_count; ++i)
        if (!install_one(metadata.dependencies[i], depth + 1)) { set_error(ARCHREPO_ERROR_DEPENDENCY); return 0; }
    return download_package(&metadata) && queue_package(&metadata, name, 0);
}

void archrepo_begin(void)
{
    requested_count = 0;
    pending_provides_size = 0;
    last_error = ARCHREPO_ERROR_NONE;
}

int archrepo_prepare(const char *package_name, archrepo_log_fn log)
{
    last_error = ARCHREPO_ERROR_NONE;
    report = log;
    int result = install_one(package_name, 0);
    if (!result && last_error == ARCHREPO_ERROR_NONE) last_error = ARCHREPO_ERROR_DEPENDENCY;
    report = 0;
    return result;
}

/* ---- System upgrade (pacman -Syu / -Qu) --------------------------------- */

int archrepo_check_updates(archrepo_update_t *updates, size_t capacity, archrepo_log_fn log)
{
    static pacman_package_t installed[PACMAN_PACKAGE_LIMIT];
    last_error = ARCHREPO_ERROR_NONE;
    int count = pacman_arch_packages(installed, PACMAN_PACKAGE_LIMIT);
    if (count < 0) { set_error(ARCHREPO_ERROR_PACKAGE_DATABASE); return -1; }
    if (count > PACMAN_PACKAGE_LIMIT) count = PACMAN_PACKAGE_LIMIT;
    size_t found = 0;
    for (int i = 0; i < count; ++i) {
        if (log) log(installed[i].name);
        package_metadata_t metadata;
        if (!fetch_metadata(installed[i].name, &metadata)) {
            /* Not in core/extra any more (or built locally): nothing to compare with. */
            if (net_https_last_error() != 0) { set_error(ARCHREPO_ERROR_METADATA); return -1; }
            continue;
        }
        if (pacman_vercmp(metadata.version, installed[i].version) <= 0) continue;
        if (found < capacity) {
            archrepo_update_t *update = &updates[found];
            size_t n = 0;
            while (installed[i].name[n]) { update->name[n] = installed[i].name[n]; ++n; }
            update->name[n] = 0;
            n = 0;
            while (installed[i].version[n]) { update->local_version[n] = installed[i].version[n]; ++n; }
            update->local_version[n] = 0;
            n = 0;
            while (metadata.version[n] && n + 1 < sizeof(update->remote_version)) {
                update->remote_version[n] = metadata.version[n]; ++n;
            }
            update->remote_version[n] = 0;
            update->download_size = metadata.compressed_size;
        }
        ++found;
    }
    return (int)found;
}

static int prepare_upgrade(const char *name, const archrepo_update_t *updates, size_t count, unsigned depth)
{
    if (!safe_component(name) || depth >= 16) { set_error(ARCHREPO_ERROR_PACKAGE_NAME); return 0; }
    int fresh = remember_request(name);
    if (fresh <= 0) return fresh == 0;
    package_metadata_t metadata;
    if (!fetch_metadata(name, &metadata)) { set_error(ARCHREPO_ERROR_METADATA); return 0; }
    remember_provides();
    for (size_t i = 0; i < metadata.dependency_count; ++i) {
        const char *dependency = metadata.dependencies[i];
        size_t u = 0;
        while (u < count && !same_text(updates[u].name, dependency)) ++u;
        if (!(u < count ? prepare_upgrade(dependency, updates, count, depth + 1) : install_one(dependency, 1))) {
            set_error(ARCHREPO_ERROR_DEPENDENCY);
            return 0;
        }
    }
    if (report) report(name);
    return download_package(&metadata) && queue_package(&metadata, name, 1);
}

int archrepo_prepare_upgrades(const archrepo_update_t *updates, size_t count, archrepo_log_fn log)
{
    last_error = ARCHREPO_ERROR_NONE;
    report = log;
    int ok = 1;
    for (size_t i = 0; ok && i < count; ++i) ok = prepare_upgrade(updates[i].name, updates, count, 0);
    if (!ok && last_error == ARCHREPO_ERROR_NONE) last_error = ARCHREPO_ERROR_DEPENDENCY;
    report = 0;
    return ok;
}

/* ---- Remote queries (pacman -Si / -Ss) ---------------------------------- */

static void write_u32(archrepo_log_fn write, uint32_t value)
{
    char digits[12], text[12];
    size_t n = 0;
    do { digits[n++] = (char)('0' + value % 10u); value /= 10u; } while (value);
    for (size_t i = 0; i < n; ++i) text[i] = digits[n - 1 - i];
    text[n] = 0;
    write(text);
}

static void write_size(archrepo_log_fn write, uint32_t bytes)
{
    if (bytes >= 1024u * 1024u) {
        uint32_t tenths = (uint32_t)(((uint64_t)bytes * 10u) / (1024u * 1024u));
        write_u32(write, tenths / 10u); write(","); write_u32(write, tenths % 10u); write(" MiB");
    } else {
        uint32_t tenths = (bytes * 10u) / 1024u;
        write_u32(write, tenths / 10u); write(","); write_u32(write, tenths % 10u); write(" KiB");
    }
}

static void write_field(archrepo_log_fn write, const char *label, const char *key)
{
    char value[1024];
    write(label);
    if (json_string(json_key(response.data, key), value, sizeof(value)) && value[0]) write(value);
    else write("Nada");
    write("\n");
}

static void write_array(archrepo_log_fn write, const char *label, const char *key, int one_per_line)
{
    const char *array = json_key(response.data, key);
    unsigned count = 0;
    write(label);
    if (array && *array == '[') {
        ++array;
        while (*array && *array != ']') {
            while (*array == ' ' || *array == '\t' || *array == '\r' || *array == '\n' || *array == ',') ++array;
            if (*array != '"') break;
            char item[256];
            if (!json_string(array, item, sizeof(item))) break;
            if (count++) write(one_per_line ? "\n                  " : "  ");
            write(item);
            ++array;
            while (*array && *array != '"') {
                if (*array == '\\' && array[1]) ++array;
                ++array;
            }
            if (*array) ++array;
        }
    }
    if (!count) write("Nada");
    write("\n");
}

int archrepo_info(const char *name, archrepo_log_fn write)
{
    last_error = ARCHREPO_ERROR_NONE;
    if (!safe_component(name)) { set_error(ARCHREPO_ERROR_PACKAGE_NAME); return -1; }
    const char *repository = fetch_package_json(name);
    if (!repository) return net_https_last_error() != 0 ? -1 : 0;
    char version[112];
    uint32_t value = 0;
    write("Repositorio     : "); write(repository); write("\n");
    write_field(write, "Nome            : ", "pkgname");
    write("Versao          : ");
    write(json_full_version(response.data, version, sizeof(version)) ? version : "?");
    write("\n");
    write_field(write, "Descricao       : ", "pkgdesc");
    write_field(write, "Arquitetura     : ", "arch");
    write_field(write, "URL             : ", "url");
    write_array(write, "Licencas        : ", "licenses", 0);
    write_array(write, "Grupos          : ", "groups", 0);
    write_array(write, "Fornece         : ", "provides", 0);
    write_array(write, "Depende de      : ", "depends", 0);
    write_array(write, "Deps opcionais  : ", "optdepends", 1);
    write_array(write, "Conflita com    : ", "conflicts", 0);
    write_array(write, "Substitui       : ", "replaces", 0);
    write("Tamanho download: ");
    if (json_u32(json_key(response.data, "compressed_size"), &value)) write_size(write, value);
    else write("?");
    write("\n");
    write("Tamanho instalado: ");
    if (json_u32(json_key(response.data, "installed_size"), &value)) write_size(write, value);
    else write("?");
    write("\n");
    write_field(write, "Empacotador     : ", "packager");
    write_field(write, "Compilado em    : ", "build_date");
    return 1;
}

/* The search answer can hold hundreds of packages, far more than the JSON
 * buffer: scan it as a stream and keep only the fields the listing shows. */
#define SEARCH_LIMIT 250u

typedef struct {
    char name[64];
    char repository[16];
    char version[112];
    char description[200];
} search_result_t;

typedef struct {
    char key[32];
    char text[256];
    char pkgver[96], pkgrel[16];
    uint32_t epoch;
    size_t used;
    uint8_t in_string, escape, unicode_digits, expect_value, in_number;
    search_result_t current;
    int has_current;
} search_stream_t;

static search_result_t search_results[SEARCH_LIMIT];
static size_t search_count, search_total;
static search_stream_t search_state;

static void copy_text(char *to, size_t capacity, const char *from)
{
    size_t n = 0;
    while (from[n] && n + 1 < capacity) { to[n] = from[n]; ++n; }
    to[n] = 0;
}

static void search_flush(search_stream_t *state)
{
    if (!state->has_current) return;
    size_t used = 0;
    char *version = state->current.version;
    version[0] = 0;
    if (state->epoch) {
        char digits[12], text[12];
        size_t n = 0;
        uint32_t epoch = state->epoch;
        do { digits[n++] = (char)('0' + epoch % 10u); epoch /= 10u; } while (epoch);
        for (size_t i = 0; i < n; ++i) text[i] = digits[n - 1 - i];
        text[n] = 0;
        used = append(version, used, sizeof(state->current.version), text);
        used = append(version, used, sizeof(state->current.version), ":");
    }
    used = append(version, used, sizeof(state->current.version), state->pkgver);
    used = append(version, used, sizeof(state->current.version), "-");
    (void)append(version, used, sizeof(state->current.version), state->pkgrel);
    ++search_total;
    if (search_count < SEARCH_LIMIT) search_results[search_count++] = state->current;
    state->has_current = 0;
    state->current.repository[0] = state->current.description[0] = 0;
    state->pkgver[0] = state->pkgrel[0] = 0;
    state->epoch = 0;
}

static void search_value(search_stream_t *state, const char *value)
{
    if (same_text(state->key, "pkgname")) {
        search_flush(state);
        copy_text(state->current.name, sizeof(state->current.name), value);
        state->has_current = 1;
    } else if (!state->has_current) {
        return;
    } else if (same_text(state->key, "repo")) {
        copy_text(state->current.repository, sizeof(state->current.repository), value);
    } else if (same_text(state->key, "pkgver")) {
        copy_text(state->pkgver, sizeof(state->pkgver), value);
    } else if (same_text(state->key, "pkgrel")) {
        copy_text(state->pkgrel, sizeof(state->pkgrel), value);
    } else if (same_text(state->key, "epoch")) {
        uint32_t epoch = 0;
        if (json_u32(value, &epoch)) state->epoch = epoch;
    } else if (same_text(state->key, "pkgdesc")) {
        copy_text(state->current.description, sizeof(state->current.description), value);
    }
}

static void search_char(search_stream_t *state, char c)
{
    if (state->in_string) {
        if (state->unicode_digits) { --state->unicode_digits; return; }
        if (state->escape) {
            state->escape = 0;
            if (c == 'u') { state->unicode_digits = 4; c = '?'; }
            else if (c == 'n' || c == 't' || c == 'r') c = ' ';
        } else if (c == '\\') { state->escape = 1; return; }
        else if (c == '"') {
            state->in_string = 0;
            state->text[state->used] = 0;
            if (state->expect_value) { search_value(state, state->text); state->expect_value = 0; }
            else copy_text(state->key, sizeof(state->key), state->text);
            return;
        }
        if (state->used + 1 < sizeof(state->text)) state->text[state->used++] = c;
        return;
    }
    if (state->in_number) {
        if (c >= '0' && c <= '9') {
            if (state->used + 1 < sizeof(state->text)) state->text[state->used++] = c;
            return;
        }
        state->in_number = 0;
        state->text[state->used] = 0;
        search_value(state, state->text);
        state->expect_value = 0;
    }
    if (c == '"') { state->in_string = 1; state->used = 0; }
    else if (c == ':') state->expect_value = 1;
    else if (state->expect_value && c >= '0' && c <= '9') {
        state->in_number = 1; state->used = 0; state->text[state->used++] = c;
    } else if (c != ' ' && c != '\t' && c != '\r' && c != '\n') state->expect_value = 0;
}

static int search_sink(const uint8_t *data, uint16_t length, void *context)
{
    search_stream_t *state = context;
    maios_busy_pump();
    for (uint16_t i = 0; i < length; ++i) search_char(state, (char)data[i]);
    return 1;
}

static int search_term_char(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
           c == '-' || c == '_' || c == '.' || c == '+';
}

int archrepo_search(const char *term, archrepo_result_fn result, void *context)
{
    last_error = ARCHREPO_ERROR_NONE;
    char path[256];
    size_t n = append(path, 0, sizeof(path), "/packages/search/json/?q=");
    for (const char *p = term; *p; ++p) {
        if (!search_term_char(*p) || n + 4 >= sizeof(path)) { set_error(ARCHREPO_ERROR_PACKAGE_NAME); return -1; }
        if (*p == '+') { path[n++] = '%'; path[n++] = '2'; path[n++] = 'B'; }
        else path[n++] = *p;
        path[n] = 0;
    }
    if (!term[0]) { set_error(ARCHREPO_ERROR_PACKAGE_NAME); return -1; }
    n = append(path, n, sizeof(path), "&repo=Core&repo=Extra&arch=x86_64&arch=any");
    if (n >= sizeof(path)) { set_error(ARCHREPO_ERROR_PACKAGE_NAME); return -1; }
    search_state = (search_stream_t){0};
    search_count = search_total = 0;
    uint16_t status = 0;
    uint32_t length = 0;
    if (!net_https_request("archlinux.org", path, "GET", 0, 0, 0,
                           search_sink, &search_state, &length, &status) || status != 200) {
        set_error(ARCHREPO_ERROR_METADATA);
        return -1;
    }
    if (search_state.in_number) search_char(&search_state, ' ');
    search_flush(&search_state);
    for (size_t i = 0; i < search_count; ++i)
        result(search_results[i].repository, search_results[i].name,
               search_results[i].version, search_results[i].description, context);
    return (int)search_total;
}
