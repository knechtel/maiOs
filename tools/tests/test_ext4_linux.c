/* Discos do Linux: o que o mkfs.ext4 e o e2fsck criam por padrão e o maiOS não
 * cria (índice de hashes, atributos em bloco próprio, grupos por inicializar), e
 * o que os checksums têm de denunciar. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/xattr.h>
#include <unistd.h>
#include "kernel_stubs.h"
#include "../../src/fs/ext4.c"
#include "../../src/fs/journal.c"
#include "../../src/fs/crc32c.c"

#define DISK_SIZE (300u * 1024u * 1024u) /* pelo menos 10 grupos: sobram alguns por inicializar */
#define NAMES 3000

static uint8_t *disk;
int virtio_blk_read_blocks(uint32_t sector, uint32_t count, uint8_t *data)
{ memcpy(data, disk + sector * 512ull, count * 1024u); return 1; }
int virtio_blk_read_block(uint32_t sector, uint8_t data[1024])
{ return virtio_blk_read_blocks(sector, 1, data); }
int virtio_blk_write_blocks(uint32_t sector, uint32_t count, const uint8_t *data)
{ assert(sector * 512ull + count * 1024u <= DISK_SIZE); memcpy(disk + sector * 512ull, data, count * 1024u); return 1; }
int virtio_blk_write_block(uint32_t sector, const uint8_t data[1024])
{ return virtio_blk_write_blocks(sector, 1, data); }
int virtio_blk_flush(void) { return 1; }
int virtio_blk_init(void) { return 1; }

static char work[] = "/tmp/maios-linux-XXXXXX", image_path[64];
static void run_shell(const char *format, const char *argument)
{
    char line[1024];
    snprintf(line, sizeof(line), format, argument, image_path);
    if (system(line)) { fprintf(stderr, "falhou: %s\n", line); abort(); }
}
static void load_image(void)
{
    FILE *file = fopen(image_path, "rb");
    mounted = 0;
    assert(file && fread(disk, 1, DISK_SIZE, file) == DISK_SIZE && !fclose(file));
}
static void check_disk(void)
{
    assert(ext4_shutdown());
    FILE *file = fopen(image_path, "wb");
    assert(file && fwrite(disk, 1, DISK_SIZE, file) == DISK_SIZE && !fclose(file));
    run_shell("e2fsck -fn %.0s%s >/dev/null 2>&1", "");
}
static uint32_t inode_flags(const char *path)
{
    uint32_t inode;
    uint8_t raw[128];
    assert(ext4_inode_number(path, &inode) && inode_read(inode, raw));
    return rd32(raw + 32);
}
static int read_text(const char *path, char text[1025])
{
    uint32_t size;
    if (!ext4_read_start(path, &size)) return 0;
    int ok = size <= 1024 && ext4_read_block(0, (uint8_t *)text);
    ext4_read_end();
    text[size <= 1024 ? size : 0] = 0;
    return ok;
}

static void test_crc(void)
{
    static const char digits[] = "123456789";
    static uint8_t data[4099];
    assert((crc32c(~0u, digits, 9) ^ ~0u) == 0xe3069283u);
    for (size_t i = 0; i < sizeof(data); ++i) data[i] = (uint8_t)(i * 31u >> 3);
    uint32_t fast = crc32c(~0u, data + 1, sizeof(data) - 1);
    crc_method = CRC_TABLE; /* uma CPU sem SSE4.2 */
    assert((crc32c(~0u, digits, 9) ^ ~0u) == 0xe3069283u && crc32c(~0u, data + 1, sizeof(data) - 1) == fast);
    crc_method = CRC_UNKNOWN;
}

/* Um disco vazio, com os arquivos copiados pelo mke2fs e o índice do e2fsck. */
static void make_disk(const char *options)
{
    char line[256];
    snprintf(line, sizeof(line), "rm -f %s && truncate -s %u %s", image_path, DISK_SIZE, image_path);
    assert(!system(line));
    snprintf(line, sizeof(line), "mke2fs -q -F -t ext4 -E lazy_itable_init=1 %s -d %s/raiz", options, work);
    run_shell("%s %s", line);
    snprintf(line, sizeof(line), "e2fsck -fyD %s >/dev/null 2>&1; e2fsck -fn %s >/dev/null 2>&1", image_path, image_path);
    assert(!system(line));
    load_image();
}
static void make_tree(void)
{
    char path[512], value[900];
    snprintf(path, sizeof(path), "mkdir -p %s/raiz/grande %s/raiz/movido", work, work);
    assert(!system(path));
    for (int i = 0; i < NAMES; ++i) {
        snprintf(path, sizeof(path), "%s/raiz/grande/arquivo-com-nome-comprido-%05d", work, i);
        FILE *file = fopen(path, "w");
        assert(file && fprintf(file, "conteudo %d\n", i) > 0 && !fclose(file));
    }
    snprintf(path, sizeof(path), "%s/raiz/atributos", work);
    FILE *file = fopen(path, "w");
    assert(file && !fclose(file));
    memset(value, 'v', sizeof(value));
    if (setxattr(path, "user.teste", value, sizeof(value), 0)) puts("sem xattr em /tmp: atributos nao testados");
}

static void test_directory(void)
{
    char name[128], text[1025], expected[64];
    uint32_t free_blocks, free_inodes;
    assert(ext4_mount());
    free_blocks = rd32(super + 12); free_inodes = rd32(super + 16);
    assert(inode_flags("/grande") & INODE_INDEXED);
    for (int i = 0; i < NAMES; i += 37) {
        sprintf(name, "/grande/arquivo-com-nome-comprido-%05d", i);
        sprintf(expected, "conteudo %d\n", i);
        assert(read_text(name, text) && !strcmp(text, expected));
    }
    /* Apagar não mexe no índice; criar o desfaz. */
    assert(ext4_chdir("/grande") && ext4_unlink("arquivo-com-nome-comprido-00007"));
    assert(inode_flags("/grande") & INODE_INDEXED);
    check_disk();
    assert(ext4_write("a", (const uint8_t *)"novo", 4) && !(inode_flags("/grande") & INODE_INDEXED));
    check_disk();
    for (int i = 0; i < 500; ++i) {
        sprintf(name, "outro-%d", i);
        assert(i % 5 ? ext4_write(name, (const uint8_t *)name, strlen(name)) : ext4_mkdir(name));
    }
    check_disk();
    assert(ext4_entry_exists("arquivo-com-nome-comprido-02999") == 1);
    assert(ext4_entry_exists("arquivo-com-nome-comprido-00007") == 0);
    /* Um diretório com índice que muda de pai. */
    uint32_t root = 2, target;
    assert(ext4_chdir("/") && ext4_inode_number("/movido", &target));
    assert(!ext4_rename_at(root, "grande", target, "grande"));
    check_disk();
    assert(read_text("/movido/grande/outro-499", text) && !strcmp(text, "outro-499"));
    assert(read_text("/atributos", text) && ext4_unlink("atributos"));
    assert(ext4_delete("movido") && ext4_sync(0));
    assert(rd32(super + 12) > free_blocks && rd32(super + 16) > free_inodes);
    check_disk();
}

/* O índice intacto também é desfeito pela troca do "..". */
static void test_move(void)
{
    uint32_t target, inode, root;
    uint8_t raw[128];
    assert(ext4_mount() && ext4_inode_number("/movido", &target));
    /* O kernel do Linux deixa na raiz do índice a cauda de quando ela era um
     * bloco comum; o e2fsprogs não. */
    assert(ext4_inode_number("/grande", &inode) && inode_read(inode, raw) && inode_map_block(inode, raw, 0, 0, &root) == 1);
    uint8_t *tail = disk + (uint64_t)(root + 1) * block_size - 12;
    tail[4] = 12; tail[7] = 0xde;
    mounted = 0;
    assert(ext4_mount());
    assert(!ext4_rename_at(2, "grande", target, "grande"));
    check_disk();
    assert(ext4_entry_exists("grande") == 0 && ext4_chdir("/movido/grande/.."));
}

/* Enche os grupos que o mke2fs não inicializou. */
static void test_groups(void)
{
    static uint8_t data[1024];
    uint32_t uninit = 0, left = 0, blocks, i = 0;
    assert(ext4_mount());
    for (uint32_t g = 0; g < group_count; ++g) uninit += (group_flags(g) & GROUP_BLOCK_UNINIT) != 0;
    blocks = rd32(super + 12);
    memset(data, 0x33, sizeof(data));
    assert(ext4_write_begin("cheio"));
    while (ext4_write_block(i, data, sizeof(data))) ++i;
    assert(ext4_write_finish(i * 1024u) && rd32(super + 12) < 16);
    for (uint32_t g = 0; g < group_count; ++g) left += (group_flags(g) & GROUP_BLOCK_UNINIT) != 0;
    assert(uninit && !left);
    check_disk();
    assert(ext4_unlink("cheio") && ext4_sync(0) && rd32(super + 12) == blocks);
    check_disk();
}

/* Um bit trocado em cada tipo de metadado é um erro de leitura. */
static void flip(uint32_t block, uint32_t offset)
{
    assert(ext4_shutdown());
    disk[(uint64_t)block * block_size + offset] ^= 0x10;
    mounted = 0;
}
static void test_damage(void)
{
    char text[1025];
    uint8_t raw[128];
    uint32_t inode, offset, physical;
    static uint8_t data[1024];

    assert(ext4_mount() && ext4_inode_number("/movido/grande", &inode) && inode_read(inode, raw));
    uint32_t table = inode_position(inode, &offset);
    flip(table, offset + 16); /* mtime do diretório */
    assert(ext4_mount() && ext4_entry_exists("movido") == 1);
    assert(!read_text("/movido/grande/arquivo-com-nome-comprido-00001", text));
    flip(table, offset + 16);
    assert(ext4_mount() && read_text("/movido/grande/arquivo-com-nome-comprido-00001", text));

    assert(ext4_inode_number("/", &inode) && inode_read(inode, raw) && inode_map_block(inode, raw, 0, 0, &physical) == 1);
    flip(physical, 40);
    assert(ext4_mount() && ext4_entry_exists("movido") == -1);
    flip(physical, 40);

    assert(ext4_mount());
    uint32_t group = 0; /* o primeiro com lugar: é o que a alocação lê */
    while (rd16(group_desc(group) + 12) < 8) ++group;
    uint32_t bitmap = rd32(group_desc(group));
    flip(bitmap, 100);
    assert(ext4_mount() && !ext4_write("x", data, 1));
    flip(bitmap, 100);

    /* Nó de extents fora do inode. */
    assert(ext4_mount() && ext4_write_begin("esparso"));
    for (uint32_t i = 0; i < 64; ++i) assert(ext4_write_block(i * 8, data, sizeof(data)));
    assert(ext4_write_finish(64 * 8 * 1024) && ext4_inode_number("/esparso", &inode) && inode_read(inode, raw));
    assert(rd16(raw + 46) == 1);
    uint32_t node = rd32(raw + 40 + 12 + 4), size;
    flip(node, 20);
    assert(ext4_mount() && ext4_read_start("esparso", &size) && !ext4_read_block(0, data));
    ext4_read_end();
    flip(node, 20);
    assert(ext4_mount());
    check_disk();

    flip(first_data_block + 1, 12); /* contagem de blocos livres do grupo 0 */
    assert(!ext4_mount() && ext4_mount_last_error() == 8);
    disk[(first_data_block + 1) * block_size + 12] ^= 0x10;
    disk[1024 + 16] ^= 1;
    assert(!ext4_mount() && ext4_mount_last_error() == 13);
    disk[1024 + 16] ^= 1;
    assert(ext4_mount());
    check_disk();
}

int main(void)
{
    static const char *const disks[] = {"", "-b 1024", "-O ^metadata_csum,uninit_bg", "-b 2048 -g 8192 -I 128 -O ^64bit"};
    assert(mkdtemp(work) && (disk = malloc(DISK_SIZE)));
    snprintf(image_path, sizeof(image_path), "%s/disco", work);
    test_crc();
    make_tree();
    for (unsigned int i = 0; i < sizeof(disks) / sizeof(disks[0]); ++i) {
        char options[128];
        snprintf(options, sizeof(options), "%s%s", strstr(disks[i], "-b") ? "" : "-b 4096 -g 8192 ", disks[i]);
        make_disk(options);
        test_directory();
        make_disk(options);
        test_move();
        test_groups();
        if (metadata_csum) test_damage();
        printf("linux: %s OK\n", options);
    }
    run_shell("rm -rf %s %.0s", work);
    free(disk);
    return 0;
}
