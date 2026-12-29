/* Copia os arquivos de uma imagem ext4 para outra, já formatada, sem root: usa o
 * driver do maiOS compilado para o hospedeiro. Usado por tools/disk-4k.sh.
 *
 *   copy_disk ORIGEM DESTINO   copia tudo (a origem só é lida)
 *   copy_disk ORIGEM           lista cada arquivo com atributos e um CRC, para
 *                              comparar as duas imagens
 *
 * O driver só monta um disco por vez, então a cópia são dois processos: um lê a
 * origem e manda os registros por um pipe ao que grava o destino. Mantém dono,
 * permissões, datas (menos o ctime), links simbólicos e físicos, FIFOs e
 * buracos. Atributos estendidos não são copiados, só contados. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* O relógio dos testes é fixo; aqui as datas de criação devem ser as de verdade. */
#define maios_realtime_offset test_realtime_offset
#include "tests/kernel_stubs.h"
#undef maios_realtime_offset
int64_t maios_realtime_offset(void) { return time(0); }

#include "../src/fs/ext4.c"
#include "../src/fs/journal.c"
#include "../src/fs/crc32c.c"

static int disk_fd;
int virtio_blk_read_blocks(uint32_t sector, uint32_t count, uint8_t *data)
{ return pread(disk_fd, data, count * 1024u, sector * 512ll) == (ssize_t)(count * 1024u); }
int virtio_blk_read_block(uint32_t sector, uint8_t data[1024])
{ return virtio_blk_read_blocks(sector, 1, data); }
int virtio_blk_write_blocks(uint32_t sector, uint32_t count, const uint8_t *data)
{ return pwrite(disk_fd, data, count * 1024u, sector * 512ll) == (ssize_t)(count * 1024u); }
int virtio_blk_write_block(uint32_t sector, const uint8_t data[1024])
{ return virtio_blk_write_blocks(sector, 1, data); }
int virtio_blk_flush(void) { return 1; } /* o disk-4k.sh faz sync no fim */
int virtio_blk_init(void) { return 1; }

static char path[8192]; /* onde a cópia está, para as mensagens */
static void fail(const char *reason)
{
    fprintf(stderr, "copy_disk: %s: %s\n", path[0] ? path : "/", reason);
    exit(1);
}
static void open_disk(const char *name, int flags)
{
    disk_fd = open(name, flags | O_CLOEXEC);
    if (disk_fd < 0) { perror(name); exit(1); }
    if (ext4_mount()) return;
    fprintf(stderr, "copy_disk: %s: o maiOS nao monta esta imagem (diagnostico %d)\n", name, ext4_mount_last_error());
    exit(1);
}

/* ENTER e LEAVE cercam o conteúdo de um diretório; DATA vem depois do seu FILE. */
enum { ENTER, LEAVE, FILE_START, DATA, FILE_END, SYMLINK, FIFO, HARDLINK };
typedef struct {
    uint32_t kind, index, length; /* DATA: unidade e bytes; SYMLINK: bytes do destino */
    ext4_info_t info;
    char name[EXT4_NAME_MAX + 1];
} record_t;

static FILE *stream; /* 0: só listar */
static uint32_t files, directories, links, with_attributes;
static uint8_t *seen; /* inodes já mandados, para os links físicos */

static void send_record(record_t *record, uint32_t kind, const void *data)
{
    record->kind = kind;
    if (!stream) return;
    if (fwrite(record, sizeof(*record), 1, stream) != 1 ||
        (data && fwrite(data, record->length, 1, stream) != 1)) fail("a gravacao parou");
}
static void print_entry(const ext4_info_t *info, const char *extra, uint32_t crc)
{
    if (!stream) printf("%s modo %o dono %u:%u mtime %u links %u tamanho %u crc %08x %s\n", path, info->mode,
                        info->uid, info->gid, info->mtime, info->links,
                        (info->mode & 0xF000) == 0x4000 ? 0 : info->size, crc, extra);
}
static int has_attributes(uint32_t inode)
{
    uint32_t offset;
    const uint8_t *table = block_view(inode_position(inode, &offset));
    if (!table) return 0;
    if (rd32(table + offset + 104)) return 1;
    uint32_t extra = inode_size > 128 ? 128u + rd16(table + offset + 128) : inode_size;
    return extra + 4 <= inode_size && rd32(table + offset + extra) == 0xea020000u;
}

static void send_file(record_t *record)
{
    static uint8_t data[UNIT_SIZE];
    uint32_t size, crc = ~0u;
    if (record->info.size == UINT32_MAX || !ext4_inode_read_start(record->info.inode, &size)) fail("arquivo ilegivel ou maior que 4 GiB");
    send_record(record, FILE_START, 0);
    for (uint32_t i = 0; (uint64_t)i * UNIT_SIZE < size; ++i) {
        uint32_t block, left = size - i * UNIT_SIZE;
        if (!ext4_read_block(i, data)) fail("erro de leitura");
        record->index = i;
        record->length = left < UNIT_SIZE ? left : UNIT_SIZE;
        if (!stream) crc = crc32c(crc, data, record->length);
        else if (inode_map_block(read_inode, read_inode_data, i / (block_size / UNIT_SIZE), 0, &block) == 1)
            send_record(record, DATA, data);
    }
    ext4_read_end();
    send_record(record, FILE_END, 0);
    print_entry(&record->info, "", crc);
}

static void walk(uint32_t directory, unsigned int depth)
{
    uint32_t position = 0, inode;
    uint8_t type;
    char name[EXT4_NAME_MAX + 1], target[4096];
    size_t length = strlen(path);
    int found;
    if (depth > 200) fail("diretorios demais, um dentro do outro");
    while ((found = ext4_next_entry(directory, &position, name, &inode, &type)) == 1) {
        if (!strcmp(name, ".") || !strcmp(name, "..")) continue;
        if (length + strlen(name) + 2 > sizeof(path)) fail("caminho longo demais");
        sprintf(path + length, "/%s", name);
        record_t record = {0};
        strcpy(record.name, name);
        if (!ext4_inode_info(inode, &record.info)) fail("inode ilegivel");
        with_attributes += has_attributes(inode) != 0;
        uint32_t kind = record.info.mode & 0xF000;
        if (kind == 0x4000) {
            ++directories;
            send_record(&record, ENTER, 0);
            print_entry(&record.info, "", 0);
            walk(inode, depth + 1);
            send_record(&record, LEAVE, 0);
        } else if (stream && seen[inode]) {
            ++links;
            send_record(&record, HARDLINK, 0);
        } else {
            ++files;
            seen[inode] = 1;
            if (kind == 0x8000) send_file(&record);
            else if (kind == 0xA000) {
                record.length = (uint32_t)ext4_inode_target(inode, target, sizeof(target));
                if (!record.length) fail("link ilegivel");
                send_record(&record, SYMLINK, target);
                print_entry(&record.info, target, 0);
            } else if (kind == 0x1000) {
                send_record(&record, FIFO, 0);
                print_entry(&record.info, "", 0);
            } else fail("dispositivo ou socket: o maiOS nao sabe cria-los");
        }
        path[length] = 0;
    }
    if (found < 0) fail("diretorio ilegivel");
}

static void set_attributes(uint32_t inode, const ext4_info_t *info)
{
    if (!ext4_inode_set(inode, EXT4_SET_MODE | EXT4_SET_UID | EXT4_SET_GID | EXT4_SET_ATIME | EXT4_SET_MTIME, info))
        fail("nao gravou os atributos");
}
static void receive(uint32_t source_inodes)
{
    static uint32_t stack[256];
    static uint8_t data[4096];
    static size_t lengths[256];
    uint32_t *copies = calloc(source_inodes + 1u, sizeof(*copies)), depth = 0, inode = 0;
    record_t record;
    uint16_t mode;
    if (!copies) fail("sem memoria");
    stack[0] = EXT4_ROOT_INODE;
    while (fread(&record, sizeof(record), 1, stream) == 1) {
        const ext4_info_t *info = &record.info;
        int error = 0;
        if (record.kind != DATA && record.kind != FILE_END && record.kind != LEAVE) {
            path[lengths[depth]] = 0;
            snprintf(path + lengths[depth], sizeof(path) - lengths[depth], "/%s", record.name);
        }
        if ((record.kind == DATA || record.kind == SYMLINK) &&
            (record.length >= sizeof(data) || fread(data, record.length, 1, stream) != 1)) fail("leitura interrompida");
        switch (record.kind) {
        case ENTER:
            /* O lost+found (e a raiz) já vêm do mke2fs. */
            if (ext4_lookup(stack[depth], record.name, &inode, &mode) != 1) {
                error = ext4_mkdir_at(stack[depth], record.name, info->mode & 07777);
                if (!error && ext4_lookup(stack[depth], record.name, &inode, &mode) != 1) error = -5;
            }
            stack[++depth] = inode;
            lengths[depth] = strlen(path);
            break;
        case LEAVE: /* só agora: criar as entradas mudou o mtime */
            set_attributes(stack[depth--], info);
            break;
        case FILE_START:
            error = ext4_create_at(stack[depth], record.name, info->mode & 07777, &inode);
            if (!error && !ext4_inode_write_begin(inode)) error = -5;
            break;
        case DATA:
            if (!ext4_write_block(record.index, data, record.length)) error = -28;
            break;
        case FILE_END:
            if (!ext4_write_finish_time(info->size, info->mtime)) error = -5;
            break;
        case SYMLINK:
            data[record.length] = 0;
            error = ext4_symlink_at(stack[depth], record.name, (const char *)data);
            break;
        case FIFO:
            error = ext4_fifo_at(stack[depth], record.name, info->mode & 07777);
            break;
        default:
            error = ext4_link_at(copies[info->inode], stack[depth], record.name);
        }
        if (!error && (record.kind == SYMLINK || record.kind == FIFO) &&
            ext4_lookup(stack[depth], record.name, &inode, &mode) != 1) error = -5;
        if (error) fail(error == -28 ? "nao coube na imagem nova" : "erro ao gravar");
        if (record.kind == FILE_END || record.kind == SYMLINK || record.kind == FIFO) {
            set_attributes(inode, info);
            copies[info->inode] = inode;
        }
    }
    free(copies);
}

int main(int argc, char **argv)
{
    if (argc != 2 && argc != 3) {
        fprintf(stderr, "Uso: %s ORIGEM [DESTINO]\n", argv[0]);
        return 2;
    }
    open_disk(argv[1], O_RDONLY);
    int ends[2];
    pid_t writer = 0;
    if (argc == 3) {
        if (pipe(ends) || (writer = fork()) < 0) { perror("copy_disk"); return 1; }
        if (!writer) {
            uint32_t source_inodes = inodes_count;
            close(ends[1]);
            close(disk_fd);
            stream = fdopen(ends[0], "rb");
            mounted = 0; /* a origem é do outro processo */
            open_disk(argv[2], O_RDWR);
            receive(source_inodes);
            if (!ext4_shutdown()) fail("erro ao fechar a imagem nova");
            return 0;
        }
        close(ends[0]);
        signal(SIGPIPE, SIG_IGN);
        stream = fdopen(ends[1], "wb");
    }
    seen = calloc(inodes_count + 1u, 1);
    if (!seen) fail("sem memoria");
    walk(EXT4_ROOT_INODE, 0);
    record_t root = {0};
    if (!ext4_inode_info(EXT4_ROOT_INODE, &root.info)) fail("raiz ilegivel");
    print_entry(&root.info, "", 0);
    if (!stream) return 0;
    send_record(&root, LEAVE, 0);
    int status = 0;
    if (fclose(stream) || waitpid(writer, &status, 0) != writer || status) return 1;
    printf("%u arquivos, %u diretorios e %u links fisicos copiados.\n", files, directories, links);
    if (with_attributes) printf("Aviso: %u arquivos tinham atributos estendidos, que nao foram copiados.\n", with_attributes);
    return 0;
}
