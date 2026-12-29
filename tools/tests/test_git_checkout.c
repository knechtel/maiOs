/* Clone do git: nomes vindos do repositório não podem sair do diretório do
 * clone, e cada clone tem o seu .git. Usa o ext4 do kernel sobre uma imagem criada pelo mke2fs. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "kernel_stubs.h"
#include "../../src/fs/ext4.c"
#include "../../src/fs/journal.c"
#include "../../src/fs/crc32c.c"
#include "../../src/packages/gitpack.c"
#include "../../third_party/bearssl/src/hash/sha1.c"
#include "../../third_party/bearssl/src/codec/enc32be.c"
#include "../../third_party/bearssl/src/codec/dec32be.c"

static uint8_t disk[16384 * 1024];

int virtio_blk_read_blocks(uint32_t sector, uint32_t count, uint8_t *data)
{
    memcpy(data, disk + sector * 512, count * 1024);
    return 1;
}
int virtio_blk_read_block(uint32_t sector, uint8_t data[1024])
{ return virtio_blk_read_blocks(sector, 1, data); }
int virtio_blk_write_blocks(uint32_t sector, uint32_t count, const uint8_t *data)
{
    memcpy(disk + sector * 512, data, count * 1024);
    return 1;
}
int virtio_blk_write_block(uint32_t sector, const uint8_t data[1024])
{ return virtio_blk_write_blocks(sector, 1, data); }
int virtio_blk_flush(void) { return 1; }
int virtio_blk_init(void) { return 1; }
int virtio_blk_read_sector(uint32_t sector, uint8_t data[512])
{
    memcpy(data, disk + sector * 512, 512);
    return 1;
}

static void format_disk(void)
{
    char path[] = "/tmp/maios-git-XXXXXX", command[256];
    int fd = mkstemp(path);
    assert(fd >= 0 && !ftruncate(fd, sizeof(disk)));
    snprintf(command, sizeof(command),
             "mke2fs -q -F -t ext4 -b 1024 -O ^has_journal,^metadata_csum,"
             "^64bit,^extent,^flex_bg,^dir_index %s", path);
    assert(!system(command));
    assert(pread(fd, disk, sizeof(disk), 0) == (ssize_t)sizeof(disk));
    close(fd);
    unlink(path);
}

typedef struct { uint8_t data[512]; uint32_t size; } tree_t;

static void tree_add(tree_t *tree, const char *mode, const char *name, const uint8_t oid[20])
{
    tree->size += (uint32_t)sprintf((char *)tree->data + tree->size, "%s %s", mode, name) + 1;
    memcpy(tree->data + tree->size, oid, 20);
    tree->size += 20;
}

static int checkout(const tree_t *tree)
{
    uint8_t oid[20];
    assert(store_git_object(2, tree->data, tree->size, oid));
    assert(ext4_chdir("/clone"));
    return checkout_tree(oid, 0);
}

static int exists(const char *path)
{
    uint32_t size;
    int found = ext4_read_start(path, &size);
    if (found) ext4_read_end();
    return found;
}

static uint32_t file_text(const char *path, char *text, uint32_t capacity)
{
    uint8_t block[1024];
    uint32_t size;
    assert(ext4_read_start(path, &size) && size < capacity && size <= sizeof(block));
    assert(!size || ext4_read_block(0, block));
    ext4_read_end();
    memcpy(text, block, size);
    text[size] = 0;
    return size;
}

static void write_text(const char *name, const void *data, uint32_t size)
{
    assert(size <= 1024 && ext4_write_begin(name));
    assert(ext4_write_block(0, data, size) && ext4_write_finish(size));
}

/* Objeto de um pack, com um bloco deflate sem compressão. */
static uint32_t pack_add(uint8_t *pack, uint32_t at, uint8_t type, const uint8_t *data, uint32_t size)
{
    uint32_t adler = 1;
    pack[at++] = (uint8_t)((size > 15 ? 0x80 : 0) | type << 4 | (size & 15));
    for (uint32_t rest = size >> 4; rest; rest >>= 7)
        pack[at++] = (uint8_t)((rest > 127 ? 0x80 : 0) | (rest & 127));
    pack[at++] = 0x78; pack[at++] = 0x01; pack[at++] = 1;
    pack[at++] = (uint8_t)size; pack[at++] = (uint8_t)(size >> 8);
    pack[at++] = (uint8_t)~size; pack[at++] = (uint8_t)(~size >> 8);
    memcpy(pack + at, data, size);
    adler_bytes(&adler, data, size);
    write_be32(pack + at + size, adler);
    return at + size + 4;
}

/* Instala em `directory` um commit com src/nome contendo `content`. */
static void clone_into(const char *directory, const char *content, const char *branch, char hex[41])
{
    uint8_t pack[1024] = "PACK", oid[20];
    char commit[256], tree_hex[41], reference[64];
    tree_t root = {0}, source = {0};
    uint32_t length = (uint32_t)strlen(content), at = 12;
    write_be32(pack + 4, 2);
    write_be32(pack + 8, 4);
    git_object_hash(3, (const uint8_t *)content, length, oid);
    tree_add(&source, "100644", "nome", oid);
    git_object_hash(2, source.data, source.size, oid);
    tree_add(&root, "40000", "src", oid);
    git_object_hash(2, root.data, root.size, oid);
    oid_to_hex(oid, tree_hex);
    uint32_t commit_length = (uint32_t)sprintf(commit,
        "tree %s\nauthor a <a@b> 1700000000 +0000\n"
        "committer a <a@b> 1700000000 +0000\n\nteste\n", tree_hex);
    git_object_hash(1, (const uint8_t *)commit, commit_length, oid);
    oid_to_hex(oid, hex);
    at = pack_add(pack, at, 3, (const uint8_t *)content, length);
    at = pack_add(pack, at, 2, source.data, source.size);
    at = pack_add(pack, at, 2, root.data, root.size);
    at = pack_add(pack, at, 1, (const uint8_t *)commit, commit_length);
    br_sha1_context hash;
    br_sha1_init(&hash);
    br_sha1_update(&hash, pack, at);
    br_sha1_out(&hash, pack + at);

    snprintf(reference, sizeof(reference), "refs/heads/%s", branch);
    assert(ext4_chdir(directory));
    write_text(".git-pack", pack, at + 20);
    assert(git_install_pack(".git-pack", hex, reference));
    char pwd[512];
    assert(ext4_pwd(pwd, sizeof(pwd)) && !strcmp(pwd, directory));
}

static void test_git_directories(void)
{
    char first[41], second[41], again[41], text[1024];
    static const char custom[] = "[remote \"origin\"]\n";
    assert(ext4_chdir("/") && ext4_mkdir("um") && ext4_mkdir("dois"));
    assert(ext4_chdir("/dois") && ext4_mkdir("fundo"));
    clone_into("/um", "primeiro\n", "main", first);
    clone_into("/dois/fundo", "segundo\n", "outra", second);
    assert(strcmp(first, second));

    /* O segundo clone não mexe no primeiro, e nada vai para a raiz do disco. */
    file_text("/um/.git/HEAD", text, sizeof(text));
    assert(!strcmp(text, "ref: refs/heads/main\n"));
    file_text("/um/.git/refs/heads/main", text, sizeof(text));
    assert(!strncmp(text, first, 40));
    file_text("/dois/fundo/.git/HEAD", text, sizeof(text));
    assert(!strcmp(text, "ref: refs/heads/outra\n"));
    file_text("/dois/fundo/.git/refs/heads/outra", text, sizeof(text));
    assert(!strncmp(text, second, 40));
    file_text("/um/src/nome", text, sizeof(text));
    assert(!strcmp(text, "primeiro\n"));
    assert(!exists("/um/.git/refs/heads/outra") && !ext4_chdir("/.git"));

    /* Buscar de novo atualiza o branch e mantém a configuração do usuário. */
    assert(ext4_chdir("/um/.git"));
    write_text("config", custom, sizeof(custom) - 1);
    clone_into("/um", "terceiro\n", "main", again);
    file_text("/um/.git/config", text, sizeof(text));
    assert(!strcmp(text, custom));
    file_text("/um/.git/refs/heads/main", text, sizeof(text));
    assert(!strncmp(text, again, 40) && strcmp(first, again));
    file_text("/um/src/nome", text, sizeof(text));
    assert(!strcmp(text, "terceiro\n"));
}

int main(void)
{
    static const char *const unsafe[] = {
        "..", ".", "/", "/victim", "../victim", "a/b", "a/../../victim"
    };
    uint8_t blob[20], subtree[20];
    format_disk();
    assert(ext4_mount());
    assert(ext4_mkdir("clone") && ext4_mkdir("victim"));
    assert(ext4_chdir("/clone") && repository_root_set());
    assert(store_git_object(3, (const uint8_t *)"oi\n", 3, blob));

    tree_t inner = {0};
    tree_add(&inner, "100644", "invasor", blob);
    assert(store_git_object(2, inner.data, inner.size, subtree));

    for (size_t i = 0; i < sizeof(unsafe) / sizeof(unsafe[0]); ++i) {
        tree_t as_directory = {0}, as_file = {0};
        /* O nome ruim vem depois de um bom: nada da árvore deve ser gravado. */
        tree_add(&as_directory, "100644", "antes", blob);
        tree_add(&as_directory, "40000", unsafe[i], subtree);
        tree_add(&as_file, "100644", "antes", blob);
        tree_add(&as_file, "100644", unsafe[i], blob);
        int directory_ok = checkout(&as_directory), file_ok = checkout(&as_file);
        int escaped = exists("/invasor") || exists("/victim/invasor");
        if (directory_ok || file_ok || escaped || exists("/clone/antes")) {
            fprintf(stderr, "nome \"%s\": diretorio=%d arquivo=%d fora_do_clone=%d\n",
                    unsafe[i], directory_ok, file_ok, escaped);
            return 1;
        }
    }

    /* Nomes comuns, inclusive os que só parecem perigosos. */
    tree_t good = {0};
    tree_add(&good, "100644", "..a", blob);
    tree_add(&good, "100644", "...", blob);
    tree_add(&good, "100644", ".gitignore", blob);
    tree_add(&good, "100755", "script.sh", blob);
    tree_add(&good, "40000", "src", subtree);
    assert(checkout(&good));
    assert(exists("/clone/..a") && exists("/clone/...") && exists("/clone/.gitignore"));
    assert(exists("/clone/script.sh") && exists("/clone/src/invasor"));
    assert(!exists("/invasor"));
    test_git_directories();
    assert(fs_depth == 0);
    return 0;
}
