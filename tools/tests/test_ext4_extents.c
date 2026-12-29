/* Extents do ext4: arquivos esparsos gravados em qualquer ordem, encolhidos e
 * apagados pelo maiOS são comparados com um modelo e conferidos pelo e2fsck e
 * pelo debugfs; os criados pelo debugfs são lidos e alterados pelo maiOS. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "kernel_stubs.h"
#include "ext4_formats.h"
#include "../../src/fs/ext4.c"
#include "../../src/fs/journal.c"
#include "../../src/fs/crc32c.c"

#define DISK_SIZE (32768u * 1024u)
#define BLOCKS 12000u

static uint8_t disk[DISK_SIZE];
static unsigned int reads;
int virtio_blk_read_blocks(uint32_t sector, uint32_t count, uint8_t *data)
{ ++reads; memcpy(data, disk + sector * 512u, count * 1024u); return 1; }
int virtio_blk_read_block(uint32_t sector, uint8_t data[1024])
{ return virtio_blk_read_blocks(sector, 1, data); }
int virtio_blk_read_sector(uint32_t sector, uint8_t data[512])
{ memcpy(data, disk + sector * 512u, 512); return 1; }
int virtio_blk_write_blocks(uint32_t sector, uint32_t count, const uint8_t *data)
{ assert(sector * 512u + count * 1024u <= DISK_SIZE); memcpy(disk + sector * 512u, data, count * 1024u); return 1; }
int virtio_blk_write_block(uint32_t sector, const uint8_t data[1024])
{ return virtio_blk_write_blocks(sector, 1, data); }
int virtio_blk_flush(void) { return 1; }
int virtio_blk_init(void) { return 1; }

static char image_path[] = "/tmp/maios-extents-XXXXXX", dump_path[] = "/tmp/maios-extents-XXXXXX";

static void save_image(void)
{
    FILE *file = fopen(image_path, "wb");
    assert(file && fwrite(disk, 1, DISK_SIZE, file) == DISK_SIZE && !fclose(file));
}
static void load_image(void)
{
    FILE *file = fopen(image_path, "rb");
    assert(file && fread(disk, 1, DISK_SIZE, file) == DISK_SIZE && !fclose(file));
}
static void debugfs(const char *command)
{
    char line[512];
    snprintf(line, sizeof(line), "debugfs -w -R '%s' %s >/dev/null 2>&1", command, image_path);
    assert(!system(line));
}
static void check_disk(void)
{
    char line[256];
    assert(ext4_shutdown());
    save_image();
    snprintf(line, sizeof(line), "e2fsck -fn %s >%s 2>&1 || { cat %s; false; }", image_path, dump_path, dump_path);
    assert(!system(line));
}
static unsigned int format_index;
static uint32_t units; /* unidades de 1 KiB por bloco do disco */
static void format(int journal)
{
    mounted = 0;
    ext4_format_image(image_path, format_index, journal, DISK_SIZE);
    load_image();
    units = 1u << rd32(disk + 1024 + 24);
}

/* Versão gravada em cada bloco (0: buraco) e tamanho do arquivo. */
static uint32_t model[BLOCKS], model_size;
static void fill(uint32_t block, uint32_t version, uint8_t data[1024])
{
    for (uint32_t i = 0; i < 256; ++i) wr32(data + i * 4, version ? version * 1000003u + block * 257u + i : 0);
}
static void write_block(uint32_t block, uint32_t version)
{
    uint8_t data[1024];
    fill(block, version, data);
    assert(ext4_write_block(block, data, sizeof(data)));
    model[block] = version;
    if (model_size < (block + 1) * 1024u) model_size = (block + 1) * 1024u;
}
static void check_file(const char *name)
{
    uint8_t data[1024], expected[1024];
    uint32_t size;
    assert(ext4_read_start(name, &size) && size == model_size);
    for (uint32_t i = 0; i * 1024u < size; ++i) {
        fill(i, model[i], expected);
        uint32_t count = size - i * 1024u < 1024u ? size - i * 1024u : 1024u;
        assert(ext4_read_block(i, data) && !memcmp(data, expected, count));
    }
    ext4_read_end();
}
/* O debugfs lê o mesmo conteúdo. */
static void check_dump(const char *name)
{
    char command[128];
    uint8_t data[1024], expected[1024];
    snprintf(command, sizeof(command), "dump %s %s", name, dump_path);
    debugfs(command);
    FILE *file = fopen(dump_path, "rb");
    assert(file);
    uint32_t at = 0;
    for (size_t count; (count = fread(data, 1, sizeof(data), file)); at += (uint32_t)count) {
        fill(at / 1024u, model[at / 1024u], expected);
        assert(!memcmp(data, expected, count));
    }
    assert(at == model_size && !fclose(file));
}
static uint32_t inode_of(const char *name, uint8_t raw[128])
{
    uint32_t inode;
    assert(ext4_inode_number(name, &inode) && inode_read(inode, raw));
    return inode;
}
static void cut(const char *name, uint32_t size)
{
    uint8_t raw[128];
    assert(ext4_inode_write_begin(inode_of(name, raw)) && ext4_write_finish(size));
    for (uint32_t i = (size + 1023u) / 1024u; i < BLOCKS; ++i) model[i] = 0;
    model_size = size;
}

static void test_patterns(int journal)
{
    uint8_t raw[128];
    uint32_t version = 0, depth_seen = 0;
    format(journal);
    assert(ext4_mount() && journaled == journal && block_size == units * 1024u);
    assert(ext4_write("vizinho", (const uint8_t *)"x", 1) && ext4_sync(0));
    uint32_t free_before = rd32(super + 12);
    for (int pattern = 0; pattern < 6; ++pattern) {
        memset(model, 0, sizeof(model));
        model_size = 0;
        assert(ext4_write_begin("f"));
        ++version;
        switch (pattern) {
        case 0:
            for (uint32_t i = 0; i < BLOCKS; ++i) write_block(i, version);
            break;
        case 1: for (uint32_t i = 0; i < BLOCKS; ++i) if (i / units % 2 == 0) write_block(i, version); break; /* só buracos */
        case 2: for (uint32_t i = BLOCKS; i--;) if (i / units % 3) write_block(i, version); break;     /* de trás para a frente */
        case 3: for (uint32_t i = 0; i < 5000; ++i) write_block((uint32_t)rand() % BLOCKS, version); break;
        case 4: /* ímpares, depois os buracos entre eles */
            for (uint32_t i = 0; i < BLOCKS; ++i) if (i / units % 2) write_block(i, version);
            for (uint32_t i = 0; i < BLOCKS; ++i) if (i / units % 2 == 0) write_block(i, version);
            break;
        default: write_block(BLOCKS - 1, version); break;
        }
        assert(ext4_write_finish(model_size));
        check_file("f");
        check_disk();
        check_dump("f");
        inode_of("f", raw);
        assert(!(rd32(raw + 32) & INODE_EXTENTS) == !use_extents);
        if (use_extents && rd16(raw + 46) > depth_seen) depth_seen = rd16(raw + 46);
        if (pattern == 0) {
            /* Em ordem, quase tudo contíguo: a raiz basta e a leitura usa pedidos grandes. */
            assert(!use_extents || (rd16(raw + 46) == 0 && rd16(raw + 42) <= 4));
            mounted = 0;
            assert(ext4_mount());
            reads = 0;
            check_file("f");
            assert(reads < BLOCKS / 20);
        }
        while (model_size > 20000) {
            cut("f", model_size - 1u - (uint32_t)rand() % (model_size / 2u));
            /* Regrava alguns no meio, com o resto da árvore no lugar. */
            assert(ext4_inode_write_begin(inode_of("f", raw)));
            ++version;
            for (int i = 0; i < 20; ++i) write_block((uint32_t)rand() % (model_size / 1024u + 1u), version);
            assert(ext4_write_finish(model_size));
            check_file("f");
            check_disk();
        }
        assert(ext4_unlink("f") && ext4_sync(0));
        assert(rd32(super + 12) == free_before);
        check_disk();
    }
    assert(!use_extents || depth_seen >= 2);
}

/* Arquivo do Linux com blocos reservados pelo fallocate: zeros até a escrita. */
static void test_unwritten(int journal)
{
    uint8_t raw[128];
    for (int round = 0; round < 12; ++round) {
        format(journal);
        save_image();
        debugfs("write /dev/null g");
        char command[64];
        snprintf(command, sizeof(command), "fallocate g 0 %u", 2000u / units - 1u);
        debugfs(command);
        debugfs("sif g size 2048000");
        load_image();
        assert(ext4_mount());
        memset(model, 0, sizeof(model));
        model_size = 2048000;
        check_file("g");
        uint32_t free_before = rd32(super + 12);
        assert(ext4_inode_write_begin(inode_of("g", raw)));
        if (round == 0) for (uint32_t i = 0; i < 2000; ++i) write_block(i, 1);
        else if (round == 1) for (uint32_t i = 2000; i--;) write_block(i, 1);
        else for (int i = 0; i < round * round * 12; ++i) write_block((uint32_t)rand() % 2000u, 1u + (uint32_t)rand() % 9u);
        assert(ext4_write_finish(model_size));
        inode_of("g", raw);
        if (round == 0) assert(rd32(super + 12) == free_before && rd16(raw + 46) == 0);
        check_file("g");
        check_disk();
        check_dump("g");
        cut("g", (uint32_t)rand() % 2048000u);
        check_file("g");
        check_disk();
        assert(ext4_unlink("g"));
        check_disk();
    }
}

/* Diretório grande, links longos e mapa indireto antigo no mesmo disco. */
static void test_names(void)
{
    char name[256];
    format(1);
    assert(ext4_mount() && ext4_mkdir("d") && ext4_chdir("d"));
    for (int i = 0; i < 600; ++i) {
        sprintf(name, "%0200d", i);
        assert(i % 2 ? ext4_symlink(name, name) : ext4_mkdir(name));
    }
    check_disk();
    char target[256];
    sprintf(name, "%0200d", 599);
    assert(ext4_readlink(name, target, sizeof(target)) == 200 && !strcmp(name, target));
    assert(ext4_chdir("/") && ext4_delete("d"));
    check_disk();

    int extents = use_extents;
    use_extents = 0; /* como num disco que ganhou extents depois */
    static uint8_t data[900000];
    memset(data, 7, sizeof(data));
    assert(ext4_write("antigo", data, sizeof(data)));
    use_extents = extents;
    check_disk();
    assert(ext4_write("antigo", data, 100000) && ext4_write("novo", data, sizeof(data)));
    check_disk();
}

/* Uma árvore inválida é um erro, não um acesso fora do lugar. */
static void test_corrupt(void)
{
    static uint8_t data[4096];
    uint8_t raw[128], saved[128], block[1024];
    uint32_t size;
    format(1);
    assert(ext4_mount() && ext4_write("f", data, sizeof(data)));
    uint32_t inode = inode_of("f", saved);
    static const struct { int at; uint32_t value; } damage[] = {
        {40, 0}, {42, 900}, {44, 0x7fff}, {46, 1}, {46, 9}, {56, 0}, {58, 1}, {60, 0}, {60, 0xffffff}
    };
    for (unsigned int i = 0; i < sizeof(damage) / sizeof(damage[0]); ++i) {
        memcpy(raw, saved, sizeof(raw));
        if (damage[i].at == 60) wr32(raw + 60, damage[i].value);
        else wr16(raw + damage[i].at, (uint16_t)damage[i].value);
        assert(inode_write(inode, raw) && ext4_read_start("f", &size));
        assert(!ext4_read_block(1, block));
        ext4_read_end();
        assert(!ext4_unlink("nada"));
    }
    assert(inode_write(inode, saved));
}

/* Disco cheio: a gravação falha, e nada fica perdido. */
static void test_full(void)
{
    static uint8_t data[1024];
    uint8_t raw[128];
    format(1);
    assert(ext4_mount() && ext4_write("a", data, 1) && ext4_sync(0));
    uint32_t free_before = rd32(super + 12), i = 0;
    assert(ext4_write_begin("f"));
    while (ext4_write_block(i, data, sizeof(data))) i += 2 * units;
    assert(ext4_write_finish(i * 1024u) && rd32(super + 12) < 6);
    check_disk();
    inode_of("f", raw);
    assert(rd16(raw + 46) >= 2 && ext4_unlink("f") && ext4_sync(0) && rd32(super + 12) == free_before);
    check_disk();
}

int main(void)
{
    int fd = mkstemp(image_path);
    assert(fd >= 0 && !close(fd));
    fd = mkstemp(dump_path);
    assert(fd >= 0 && !close(fd));
    for (format_index = 0; format_index < EXT4_FORMATS; ++format_index) {
        /* Com e sem journal só no formato antigo e no padrão. */
        int both = format_index == 0 || format_index == 2;
        for (int journal = !both; journal < 2; ++journal) {
            test_patterns(journal);
            if (use_extents) test_unwritten(journal);
        }
        test_names();
        if (use_extents) {
            test_corrupt();
            test_full();
        }
        printf("extents: %s OK\n", ext4_formats[format_index].name);
    }
    unlink(image_path);
    unlink(dump_path);
    return 0;
}
