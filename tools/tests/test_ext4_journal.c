/* Journal do ext4 sob quedas de energia. O disco simulado tem cache volátil: só
 * o FLUSH torna as escritas duráveis, e uma queda guarda um subconjunto
 * qualquer dos setores ainda não gravados (menos o superbloco: como no Linux, os
 * 1024 bytes dele precisam chegar inteiros para o checksum conferir). Cada queda é conferida duas vezes,
 * recuperada pelo e2fsck e pelo maiOS. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "kernel_stubs.h"
#include "ext4_formats.h"
#include "../../src/fs/ext4.c"
#include "../../src/fs/journal.c"
#include "../../src/fs/crc32c.c"

#define DISK_SIZE (16384u * 1024u)
#define SECTORS (DISK_SIZE / 512u)
#define FILES 24u
#define DIRECTORIES 3u
#define SNAPSHOTS 6u

static uint8_t disk[DISK_SIZE], durable[DISK_SIZE], blank[DISK_SIZE];
static struct { uint32_t sector; uint8_t data[512]; } *unflushed;
static size_t unflushed_count, unflushed_capacity;
static uint32_t write_count, crash_at;
static int fail_after = -1; /* escritas até o disco começar a falhar */

/* O que o programa gravou; touched: mudou desde o último sync. */
typedef struct { uint8_t exists, touched, version; uint32_t size; } model_t;
static model_t model[FILES];
typedef struct { uint8_t *image; model_t model[FILES]; } snapshot_t;
static snapshot_t snapshots[SNAPSHOTS];
static unsigned int snapshot_count;
static unsigned int crashes, recovered;

static void take_snapshot(void)
{
    if (snapshot_count == SNAPSHOTS) return;
    snapshot_t *snapshot = &snapshots[snapshot_count++];
    snapshot->image = malloc(DISK_SIZE);
    assert(snapshot->image);
    memcpy(snapshot->image, durable, DISK_SIZE);
    unsigned int chance = (unsigned int)rand() % 5u; /* de nada até tudo */
    int kept = 0;
    for (size_t i = 0; i < unflushed_count; ++i) {
        if (unflushed[i].sector != 3) kept = (unsigned int)rand() % 4u < chance;
        if (kept) memcpy(snapshot->image + unflushed[i].sector * 512u, unflushed[i].data, 512);
    }
    memcpy(snapshot->model, model, sizeof(model));
}

int virtio_blk_read_blocks(uint32_t sector, uint32_t count, uint8_t *data)
{
    memcpy(data, disk + sector * 512u, count * 1024u);
    return 1;
}
int virtio_blk_read_block(uint32_t sector, uint8_t data[1024])
{ return virtio_blk_read_blocks(sector, 1, data); }
int virtio_blk_read_sector(uint32_t sector, uint8_t data[512])
{ memcpy(data, disk + sector * 512u, 512); return 1; }
int virtio_blk_write_blocks(uint32_t sector, uint32_t count, const uint8_t *data)
{
    assert(sector + count * 2u <= SECTORS);
    if (!fail_after) return 0;
    if (fail_after > 0) --fail_after;
    memcpy(disk + sector * 512u, data, count * 1024u);
    for (uint32_t i = 0; i < count * 2u; ++i) {
        if (unflushed_count == unflushed_capacity) {
            unflushed_capacity = unflushed_capacity ? unflushed_capacity * 2 : 4096;
            unflushed = realloc(unflushed, unflushed_capacity * sizeof(*unflushed));
            assert(unflushed);
        }
        unflushed[unflushed_count].sector = sector + i;
        memcpy(unflushed[unflushed_count++].data, data + i * 512u, 512);
    }
    if (++write_count == crash_at) {
        take_snapshot();
        crash_at = write_count + 1u + (uint32_t)rand() % 60u;
    }
    return 1;
}
int virtio_blk_write_block(uint32_t sector, const uint8_t data[1024])
{ return virtio_blk_write_blocks(sector, 1, data); }
int virtio_blk_flush(void)
{
    if (!fail_after) return 0;
    memcpy(durable, disk, DISK_SIZE);
    unflushed_count = 0;
    return 1;
}
int virtio_blk_init(void) { return 1; }

static void load_disk(const uint8_t *image)
{
    mounted = 0; /* a máquina caiu: nada do que estava em memória vale */
    active_inode = read_inode = 0;
    memcpy(disk, image, DISK_SIZE);
    memcpy(durable, image, DISK_SIZE);
    unflushed_count = 0;
    crash_at = 0;
    fail_after = -1;
}

static char image_path[] = "/tmp/maios-journal-XXXXXX";
static void write_image(const uint8_t *image)
{
    FILE *file = fopen(image_path, "wb");
    assert(file && fwrite(image, 1, DISK_SIZE, file) == DISK_SIZE && !fclose(file));
}
static void read_image(uint8_t *image)
{
    FILE *file = fopen(image_path, "rb");
    assert(file && fread(image, 1, DISK_SIZE, file) == DISK_SIZE && !fclose(file));
}
static int run_tool(const char *format)
{
    char command[512];
    snprintf(command, sizeof(command), format, image_path);
    return system(command);
}
static void check_clean(const uint8_t *image)
{
    write_image(image);
    if (run_tool("e2fsck -fn %s >/dev/null 2>&1")) {
        (void)run_tool("e2fsck -fn %s");
        assert(!"e2fsck encontrou erros");
    }
}

/* ---- Programa ---------------------------------------------------------- */

static void file_name(unsigned int id, char *name)
{ sprintf(name, "/d%u/arquivo%u", id % DIRECTORIES, id); }

static uint8_t pattern(unsigned int id, uint8_t version, uint32_t offset)
{ return offset % 1024u < 4 ? (uint8_t)(0x40 + id) : (uint8_t)(version * 7u + offset / 1024u); }

static uint32_t random_size(void)
{
    switch (rand() % 4) {
    case 0: return (uint32_t)rand() % 60u;
    case 1: return (uint32_t)rand() % 12000u;
    case 2: return (uint32_t)rand() % 60000u;
    default: return (uint32_t)rand() % 700000u; /* passa do indireto simples */
    }
}
static void program_write(unsigned int id)
{
    char name[64], old[512];
    uint8_t data[1024];
    file_name(id, name);
    model_t *file = &model[id];
    file->touched = 1;
    ++file->version;
    uint32_t size = random_size();
    if (size % 1024u && size % 1024u < 4) size += 4; /* todo bloco leva a marca do arquivo inteira */
    char *leaf = strrchr(name, '/');
    *leaf++ = 0;
    assert(ext4_pwd(old, sizeof(old)) && ext4_chdir(name) && ext4_write_begin(leaf));
    for (uint32_t at = 0; at < size; at += 1024u) {
        uint32_t count = size - at < 1024u ? size - at : 1024u;
        for (uint32_t i = 0; i < count; ++i) data[i] = pattern(id, file->version, at + i);
        assert(ext4_write_block(at / 1024u, data, count));
    }
    assert(ext4_write_finish(size) && ext4_chdir(old));
    file->exists = 1;
    file->size = size;
}
static void program_remove(unsigned int id)
{
    char name[64], old[512];
    if (!model[id].exists) return;
    file_name(id, name);
    model[id].touched = 1;
    char *leaf = strrchr(name, '/');
    *leaf++ = 0;
    assert(ext4_pwd(old, sizeof(old)) && ext4_chdir(name) && ext4_unlink(leaf) && ext4_chdir(old));
    model[id].exists = 0;
}
/* Diretórios, links e trocas de nome, que não entram no modelo. */
static void program_names(void)
{
    char target[200];
    int length = 40 + rand() % 150;
    memset(target, 'x', (size_t)length);
    target[length] = 0;
    assert(ext4_chdir("/"));
    if (ext4_entry_exists("extra") == 1) {
        assert(ext4_delete("extra"));
        return;
    }
    assert(ext4_mkdir("extra") && ext4_chdir("extra"));
    for (int i = 0, count = 5 + rand() % 60; i < count; ++i) {
        char name[128];
        sprintf(name, "%0100d", i);
        assert(i % 3 ? ext4_symlink(target, name) : ext4_mkdir(name));
    }
    assert(ext4_write("a", (const uint8_t *)"a", 1) && ext4_write("b", (const uint8_t *)"b", 1));
    assert(ext4_rename("a", "b") && ext4_link("b", "c") && ext4_chdir("/"));
}
static void synced(void)
{
    for (unsigned int i = 0; i < FILES; ++i) model[i].touched = 0;
}
static void run_program(unsigned int steps)
{
    uint32_t errors = ext4_write_errors();
    for (unsigned int i = 0; i < steps; ++i) {
        int action = rand() % 100;
        unsigned int id = (unsigned int)rand() % FILES;
        if (action < 50) program_write(id);
        else if (action < 75) program_remove(id);
        else if (action < 82) program_names();
        else if (action < 90) { assert(ext4_sync(&errors)); synced(); }
        else {
            /* O que a tarefa do journal faz pelo relógio. */
            fs_lock_enter();
            assert(journal_checkpoint());
            if (action < 95) assert(journal_quiesce());
            fs_lock_leave();
            synced();
        }
    }
}

/* ---- Conferência ------------------------------------------------------- */

static void check_files(const model_t *expected)
{
    static uint8_t data[1024];
    for (unsigned int id = 0; id < FILES; ++id) {
        char name[64];
        uint32_t size;
        file_name(id, name);
        int exists = ext4_read_start(name, &size);
        /* Intocado desde o último sync: tem de estar exatamente como ficou. */
        if (!expected[id].touched) {
            assert(exists == expected[id].exists);
            if (exists) assert(size == expected[id].size);
        }
        if (!exists) continue;
        for (uint32_t at = 0; at < size; at += 1024u) {
            assert(ext4_read_block(at / 1024u, data));
            uint32_t count = size - at < 1024u ? size - at : 1024u;
            for (uint32_t i = 0; i < count; ++i) {
                /* Nunca o conteúdo de outro arquivo, mesmo num gravado pela metade
                 * (que pode ter zeros: o fim do último bloco ao encolher). */
                if (i < 4) assert(data[i] == 0x40 + id || (expected[id].touched && !data[i]));
                else if (!expected[id].touched)
                    assert(data[i] == pattern(id, expected[id].version, at + i));
            }
        }
        ext4_read_end();
    }
}
static void check_snapshot(const snapshot_t *snapshot)
{
    static uint8_t repaired[DISK_SIZE];
    ++crashes;
    write_image(snapshot->image);
    int status = run_tool("e2fsck -p -E journal_only %s >/dev/null 2>&1");
    assert(status == 0 || WEXITSTATUS(status) == 1);
    read_image(repaired);
    check_clean(repaired);
    load_disk(repaired);
    assert(ext4_mount() && !replayed_transactions);
    check_files(snapshot->model);

    load_disk(snapshot->image);
    assert(ext4_mount());
    recovered += replayed_transactions != 0;
    check_files(snapshot->model);
    /* O disco recuperado continua gravável e fecha limpo. */
    assert(ext4_write("depois", (const uint8_t *)"ok", 2));
    assert(ext4_shutdown());
    assert(!(disk[1024 + 96] & INCOMPAT_RECOVER));
    check_clean(durable);
}

static void format_disk(unsigned int format)
{
    ext4_format_image(image_path, format, 1, DISK_SIZE);
    read_image(blank);
}

static void test_crashes(unsigned int seed)
{
    srand(seed);
    load_disk(blank);
    memset(model, 0, sizeof(model));
    snapshot_count = 0;
    assert(ext4_mount());
    assert(ext4_mkdir("d0") && ext4_mkdir("d1") && ext4_mkdir("d2") && ext4_sync(0));
    crash_at = write_count + 1u + (uint32_t)rand() % 300u;
    run_program(150);
    crash_at = 0;
    assert(ext4_shutdown());
    check_clean(durable);
    synced();
    load_disk(durable);
    assert(ext4_mount() && !replayed_transactions);
    check_files(model);
    for (unsigned int i = 0; i < snapshot_count; ++i) {
        check_snapshot(&snapshots[i]);
        free(snapshots[i].image);
    }
}

/* Uma falha de escrita no commit deixa o disco na última transação confirmada. */
static void test_failure(void)
{
    load_disk(blank);
    assert(ext4_mount() && ext4_write("a", (const uint8_t *)"a", 1) && ext4_sync(0));
    assert(ext4_write("b", (const uint8_t *)"b", 1));
    uint32_t seen = ext4_write_errors();
    fail_after = 2;
    assert(!ext4_sync(&seen));
    fail_after = -1;
    ext4_journal_stats_t stats;
    ext4_journal_stats(&stats);
    assert(stats.state == -1 && !ext4_write("c", (const uint8_t *)"c", 1) && !ext4_sync(&seen));
    static uint8_t image[DISK_SIZE];
    memcpy(image, disk, DISK_SIZE);
    load_disk(image);
    assert(ext4_mount() && ext4_entry_exists("a") == 1 && ext4_entry_exists("c") == 0);
    assert(ext4_shutdown());
    check_clean(durable);
}

/* Um arquivo que encolhe devolve os blocos, mesmo os deixados por versões antigas. */
static void test_shrink(void)
{
    static uint8_t data[400000];
    load_disk(blank);
    assert(ext4_mount());
    assert(ext4_write("f", data, 1) && ext4_sync(0));
    uint32_t before = rd32(super + 12);
    static const uint32_t sizes[] = {0, 1024, 12 * 1024, 12 * 1024 + 1, 268 * 1024, 268 * 1024 + 1, 390000};
    for (unsigned int i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
        assert(ext4_write("f", data, sizeof(data)) && ext4_write("f", data, sizes[i]));
        assert(ext4_sync(0));
        check_clean(durable);
    }
    assert(ext4_write("f", data, 1) && rd32(super + 12) == before);

    assert(ext4_write("g", data, sizeof(data)));
    uint32_t inode;
    uint8_t raw[128];
    assert(ext4_inode_number("g", &inode) && inode_read(inode, raw));
    wr32(raw + 4, 10);
    if (rd32(raw + 32) & INODE_EXTENTS) return; /* nunca existiu com extents */
    assert(inode_write(inode, raw) && ext4_write("g", data, 10) && ext4_sync(0));
    check_clean(durable);
}

/* Log escrito pelo debugfs, com revogação e um bloco que começa com a marca do
 * journal: o maiOS tem de chegar ao mesmo resultado que o e2fsck. Com checksums,
 * o maiOS passa a escrever o log no formato v3, como depois de o Linux montar. */
static void test_foreign_log(int checksums)
{
    static uint8_t image[DISK_SIZE], expected[DISK_SIZE];
    char data_path[] = "/tmp/maios-journal-dados-XXXXXX", command[512];
    uint8_t data[8192];
    load_disk(blank);
    assert(ext4_mount());
    uint32_t size = block_size, first = DISK_SIZE / size * 3 / 4;
    memset(data, 0x5a, sizeof(data));
    put32(data, LOG_MAGIC);
    int fd = mkstemp(data_path);
    assert(fd >= 0 && write(fd, data, 2 * size) == (ssize_t)(2 * size) && !close(fd));
    write_image(blank);
    snprintf(command, sizeof(command),
             "printf 'jo%s\\njw -b %u,%u %s\\njw -r %u\\njc\\n' | debugfs -w %s >/dev/null 2>&1",
             checksums ? " -c" : "", first, first + 1, data_path, first + 1, image_path);
    assert(!system(command));
    unlink(data_path);
    read_image(image);
    int status = run_tool("e2fsck -p -E journal_only %s >/dev/null 2>&1");
    assert(status == 0 || WEXITSTATUS(status) == 1);
    read_image(expected);
    load_disk(image);
    assert(ext4_mount() && replayed_transactions == 2 && log_csum == checksums);
    assert(!memcmp(disk + first * size, data, size));
    assert(memcmp(disk + (first + 1) * size, data + size, size));
    assert(!memcmp(disk + first * size, expected + first * size, 2 * size));
    if (!checksums) return;

    /* Um checksum errado no commit: a transação não vale. */
    load_disk(image);
    uint32_t commits = 0;
    for (uint32_t at = 0; at < DISK_SIZE; at += size)
        if (get32(disk + at) == LOG_MAGIC && get32(disk + at + 4) == LOG_COMMIT) { ++commits; disk[at + COMMIT_SUM] ^= 1; }
    assert(commits == 2 && ext4_mount() && !replayed_transactions);

    /* As quedas seguintes usam este journal. */
    load_disk(expected);
    assert(ext4_mount() && log_csum && ext4_shutdown());
    check_clean(durable);
    memcpy(blank, durable, DISK_SIZE);
}

int main(void)
{
    const char *seeds = getenv("JOURNAL_SEEDS"); /* mais rodadas: JOURNAL_SEEDS=200 */
    unsigned int count = seeds ? (unsigned int)atoi(seeds) : 5u;
    int fd = mkstemp(image_path);
    assert(fd >= 0 && !close(fd));
    for (unsigned int format = 0; format < EXT4_FORMATS; ++format) {
        format_disk(format);
        test_shrink();
        test_failure();
        test_foreign_log(0);
        for (unsigned int seed = 1; seed <= count; ++seed) test_crashes(seed);
        if (!metadata_csum) continue;
        test_foreign_log(1);
        for (unsigned int seed = 1; seed <= count; ++seed) test_crashes(seed);
    }
    unlink(image_path);
    printf("%u quedas, %u com transacoes a recuperar\n", crashes, recovered);
    assert(recovered);
    return 0;
}
